/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dbg_hold.h"
#include "dbg/dbg_config.h"
#include "dbg/dbg_region.h"
#include "hold_cfg.h"
#include "hpm_arm.h"
#include "ob_settings.h"
#include "sideload_main.h"
#include "string.h"
#include "tps6598x.h"
#include "ui.h"
#include "uartproxy.h"
#include "usb.h"
#include "utils.h"
#include "vsprintf.h"
#include "xnuboot.h"

enum hold_verdict hold_verdict = HOLD_DARK;

#define HPM_STATUS_LEN 5 /* bytes of the port controller's STATUS register */

#define HOLD_VDM_POLL_MS 10

/* OB_HOLD_PLAIN (openboot/Makefile, default 0 = the VDM/KIS hold exactly as before): the OBLink plain-USB hold. A bus reset proves a host, and the host program's DTR on the CDC port
 * (the handshake) within HOLD_HANDSHAKE_MS proves an OBLink host, else the boot goes on dark as configured.
 *   0  old: the debugusb VDM record or any bus reset decides DEBUG; nothing new is compiled in the decision.
 *   1  plain only: hpm0's VDM record is never read or used.
 *   2  hybrid: the VDM record decides DEBUG at once, exactly as in 0 (it is still polled for the whole window); a bus reset without a VDM record needs the DTR handshake. */
#ifndef OB_HOLD_PLAIN
#define OB_HOLD_PLAIN 0
#endif
#ifndef OB_HPM_ARM
#define OB_HPM_ARM 0
#endif
#ifndef OB_HOLD_WIN_MS
#define OB_HOLD_WIN_MS 1500
#endif
#ifndef OB_HOLD_POLL
#define OB_HOLD_POLL 0
#endif
#define OB_HPM_ARM_DEFAULT OB_HPM_ARM /* dbg_hold.o is built with the same -DOB_HPM_ARM as hpm_arm.o (Makefile) */
/* OB_HOLD_PLAIN is the build's default; the ob-hold setting (hold_cfg.h, `obset ob-hold <mode>,<arm>,<window ms>,<poll>`) overrides it at run time: all three paths are compiled in. */
static struct hold_cfg cfg;
#define HOLD_PLAIN_ON (cfg.mode != 0)
#define HOLD_VDM_ON   (cfg.mode != 1)

static const char *const verdict_name[] = {[HOLD_DARK] = "dark", [HOLD_DEBUG] = "debug", [HOLD_HELD] = "held"};

/* hold: plug=<0|1|?> reset=<ms|-> verdict=<dark|debug>; main.c adds the debug line once the debug core is up */
static void say_verdict(bool plug_known, bool plug_present, bool reset_seen, u32 reset_ms, enum hold_verdict v)
{
    char plug[2] = {plug_known ? '0' + plug_present : '?', 0};
    char reset[12] = "-";

    if (reset_seen)
        snprintf(reset, sizeof reset, "%u", reset_ms);
    printf("hold: plug=%s reset=%s verdict=%s\n", plug, reset, verdict_name[v]);
}

/* The after-the-fact record of the hold (dbg_hold_summary): one line, also printed to the console (so it is in the lifeline ring) and copied into the debug mailbox, where `info` shows it. */
static char hold_summary[200] = "hold: not run";

/* The hold's lines that must outlive the lifeline ring's lapping (the debug core prints several lines a second into it): the cfg line and the diag lines, kept in a small buffer that dbg_prepare
 * copies into the mailbox (hold_log) and OBLink replays after the [hold] summary. Full: the start, gadget-up and verdict lines; the periodic window lines are cut to HOLD_LOG_WINDOW chars. */
#define HOLD_LOG_MAX    3072
#define HOLD_LOG_WINDOW 200
static char hold_log[HOLD_LOG_MAX];
static u32 hold_log_n;

static void __attribute__((unused)) hlog(const char *s, u32 max)
{
    for (u32 i = 0; s[i] && i < max && hold_log_n + 2 < HOLD_LOG_MAX; i++)
        hold_log[hold_log_n++] = s[i];
    if (hold_log_n + 1 < HOLD_LOG_MAX)
        hold_log[hold_log_n++] = '\n';
    hold_log[hold_log_n] = 0;
}

const char *dbg_hold_log(void)
{
    return hold_log;
}

const char *dbg_hold_summary(void)
{
    return hold_summary;
}

void dbg_hold_show(void)
{
    char l[UI_LOG_MSG];
    const char *p = hold_summary;

    while (*p) {
        u32 n = 0;

        while (*p && n < sizeof l - 1)
            l[n++] = *p++;
        l[n] = 0;
        ui_log(hold_verdict == HOLD_DARK ? UIL_WARN : UIL_INFO, "hold", l);
    }
}

#if !OB_HOLD

enum hold_verdict dbg_hold_detect(void)
{
    hold_verdict = HOLD_DARK;
    say_verdict(false, false, false, 0, HOLD_DARK);
    snprintf(hold_summary, sizeof hold_summary, "hold: verdict=dark mode=0 hpm0_status=? vdm=0 usbrst=0 reset_ms=- hs=0 gadget=not-started why=OB_HOLD=0");
    return HOLD_DARK;
}

#else

static struct {
    u64 t0;
    bool plug_known, plug_present;
    bool reset_seen, decided, vdm, hs_seen;
    u32 reset_ms;
    u8 gadget; /* 0 not started, 1 up, 2 failed */
    u32 diag_n, diag_next_ms; /* the periodic diagnostics lines: how many, and when the next is due */
    char start_status[16]; /* hpm0 STATUS (5 bytes) as hex at the start of the hold */
    u64 t_vdm;
    enum hold_verdict v;
} st;

static u32 since_up_ms(void)
{
    return ticks_to_msecs(get_ticks() - st.t0);
}

#define HOLD_DIAG_MAX 14       /* periodic diagnostics lines per hold, then silence (the verdict line is always printed) */
#define HOLD_DIAG_EVERY_MS 250

/* `hold: diag t=<ms> <what>: hpm0 <STATUS DATA_STATUS MODE VDM mailbox> | usb <atc phy, pipe handler, dwc3 run state and event counters>`: all read only. */
/* Log a long string to the screen in pieces that fit one log message. */
static void log_pieces(const char *pre, const char *text)
{
    char l[UI_LOG_MSG];
    u32 pl = 0, n;

    while (pre[pl])
        pl++;
    while (*text) {
        for (n = 0; n < pl; n++)
            l[n] = pre[n];
        while (*text && n < UI_LOG_MSG - 1)
            l[n++] = *text++;
        l[n] = 0;
        ui_log(UIL_INFO, "hold", l);
    }
}

static void hold_diag(const char *what, u32 t)
{
    char h[160], u[260], d[460];

    hpm_arm_snapshot(h, sizeof h);
    u[0] = 0;
    if (st.gadget == 1)
        usb_iodev_diag(u, sizeof u);
    snprintf(d, sizeof d, "hold: diag t=%u %s: hpm0 %s | usb %s", t, what, h, u[0] ? u : "no gadget");
    printf("%s\n", d);
    hlog(d, what[0] == 'w' ? HOLD_LOG_WINDOW : sizeof d); /* "window" lines are the periodic ones */
    {   /* the screen's Logs page and the ring, whatever the verdict: one line per half so the 146-char log message limit does not cut them */
        char l[UI_LOG_MSG];

        snprintf(l, sizeof l, "diag t=%u %s: hpm0 %s", t, what, h);
        ui_log(UIL_INFO, "hold", l);
        if (u[0]) {
            snprintf(l, sizeof l, "diag t=%u usb ", t);
            log_pieces(l, u);
        }
    }
}

/* uartproxy_run's idle hook: the windows of design B2. true = decided, the loop returns. */
static bool hold_idle(void)
{
    struct hold_in in = {.plug_known = st.plug_known, .plug_present = st.plug_present, .now_ms = since_up_ms(), .connect_ms = cfg.win_ms};

    if (cfg.poll)
        hpm_arm_poll(); /* the main loop's port watch and role fix, rate-limited by itself (HPM_POLL_MS) */
    if (st.diag_n < HOLD_DIAG_MAX && in.now_ms >= st.diag_next_ms) {
        st.diag_next_ms = in.now_ms + HOLD_DIAG_EVERY_MS;
        st.diag_n++;
        hold_diag("window", in.now_ms);
    }

    if (!st.reset_seen && usb_iodev_bus_resets()) {
        st.reset_seen = true;
        st.reset_ms = in.now_ms;
    }
    in.reset_seen = st.reset_seen;
    if (HOLD_PLAIN_ON) {
        in.hs_required = true;
        in.reset_ms = st.reset_ms;
        in.handshake_ms = 0;
        if (st.reset_seen && !st.hs_seen && usb_iodev_dtr()) {
            st.hs_seen = true;
            printf("hold: oblink handshake (DTR) at %u ms\n", in.now_ms);
        }
        in.hs_seen = st.hs_seen;
    }
    if (HOLD_VDM_ON && (cfg.mode == 2 ? true : !st.reset_seen) && !st.vdm && ticks_to_msecs(get_ticks() - st.t_vdm) >= HOLD_VDM_POLL_MS) { /* two read-only HPM reads, at most one pair per HOLD_VDM_POLL_MS */
        st.t_vdm = get_ticks();
        st.vdm = hpm_arm_debugusb_present();
    }
    in.hpm_debugusb = st.vdm;
    st.decided = hold_decide(&in, &st.v);
    return st.decided;
}

/* Powers hpm0, which nothing on the debug path powers any more (the stage that chainloaded us did), and reads its status once. */
static int hpm0_status(char *hpm_path, tps6598x_dev_t *tps, void *data)
{
    u8 raw[HPM_STATUS_LEN];

    (void)data;
    if (tps6598x_powerup(tps) < 0)
        printf("hold: tps6598x_powerup failed for %s\n", hpm_path);
    if (tps6598x_read_status(tps, raw, sizeof raw)) {
        printf("hold: hpm0 status=?\n");
    } else {
        printf("hold: hpm0 status=");
        for (u32 i = 0; i < sizeof raw; i++)
            printf("%02x", raw[i]);
        printf("\n");
        /* Which bit means "plug present" is open until the G2 gate has read it with the cable in and out (design U6). */
    }
    return HPM_ACTION_STOP;
}

static bool is_hpm0(char *hpm_path, void *data)
{
    size_t len = strlen(hpm_path);

    (void)data;
    return len >= 4 && !strcmp(hpm_path + len - 4, "hpm0");
}

static const char *const gadget_name[] = {"not-started", "up", "failed"};

/* The one-line record of the hold, built once at the verdict; also printed (the lifeline ring keeps it) and kept for the debug mailbox (dbg_hold_summary). */
static void record_summary(const char *why)
{
    char h[160], hexst[16] = "?";
    u32 n = 0;

    hpm_arm_snapshot(h, sizeof h);
    if (h[0] == 's' && h[1] == 't' && h[2] == '=') { /* "st=<10 hex> ds=..." */
        while (h[3 + n] && h[3 + n] != ' ' && n < sizeof hexst - 1) {
            hexst[n] = h[3 + n];
            n++;
        }
        hexst[n] = 0;
    }
    char reset[12] = "-";

    if (st.reset_seen)
        snprintf(reset, sizeof reset, "%u", st.reset_ms);
    snprintf(hold_summary, sizeof hold_summary, "hold: verdict=%s mode=%u hpm0_status=%s vdm=%u usbrst=%u reset_ms=%s hs=%u gadget=%s why=%s arm=%u win=%u poll=%u cfg=%s", verdict_name[st.v],
             cfg.mode, hexst, st.vdm, st.reset_seen ? usb_iodev_bus_resets() : 0, reset, st.hs_seen, gadget_name[st.gadget], why, cfg.arm, cfg.win_ms, cfg.poll, cfg.src ? "ob-hold" : "build");
    printf("%s\n", hold_summary);
    {   /* the screen's Logs page (source `hold`), for a boot nobody could read the console of: the short form, then the controller's counters */
        char l[150], u[260];

        snprintf(l, sizeof l, "verdict=%s mode=%u st=%s vdm=%u usbrst=%u rst_ms=%s hs=%u gadget=%s why=%s", verdict_name[st.v], cfg.mode, hexst, st.vdm, st.reset_seen ? usb_iodev_bus_resets() : 0, reset,
                 st.hs_seen, gadget_name[st.gadget], why);
        ui_log(st.v == HOLD_DARK ? UIL_WARN : UIL_INFO, "hold", l);
        snprintf(l, sizeof l, "cfg arm=%u win=%u poll=%u from=%s why=%s", cfg.arm, cfg.win_ms, cfg.poll, cfg.src ? "ob-hold" : "build", why);
        ui_log(UIL_INFO, "hold", l);
        if (st.gadget == 1) {
            usb_iodev_diag(u, sizeof u);
            log_pieces("usb ", u);
        }
    }
}

/* The settings line: what the build says, what the ob-hold variable said, what runs. */
static void cfg_resolve(void)
{
    const struct ob_settings *os = ob_settings_boot();

    cfg = hold_cfg_resolve(os, OB_HOLD_PLAIN, OB_HPM_ARM_DEFAULT, OB_HOLD_WIN_MS, OB_HOLD_POLL);
    char c[300];

    snprintf(c, sizeof c, "hold: cfg mode=%u arm=%u win=%u poll=%u from %s (build OB_HOLD_PLAIN=%d OB_HPM_ARM=%d OB_HOLD_WIN_MS=%d OB_HOLD_POLL=%d; ob-hold %s \"%s\")", cfg.mode, cfg.arm, cfg.win_ms, cfg.poll,
             cfg.src ? "ob-hold" : "build defaults", OB_HOLD_PLAIN, OB_HPM_ARM_DEFAULT, OB_HOLD_WIN_MS, OB_HOLD_POLL, os->store != OBST_OK ? "store-unreadable" : os->state[OBV_HOLD] == OBVS_OK ? "ok" : os->state[OBV_HOLD] == OBVS_BAD ? "BAD-ignored" : "absent",
             os->store == OBST_OK ? os->raw[OBV_HOLD] : "");
    printf("%s\n", c);
    hlog(c, sizeof c);
}

/* A sideload from a debug-hold session: the host is the one that pushed this image, so no gadget and no window to race (a bus reset that comes after HOLD_CONNECT_MS made
 * sl-c22 dark, no KIS, with the host there). The debug core brings its own KIS port up and waits for the host to enumerate whenever it does. */
static void inherited_verdict(void)
{
    hold_verdict = HOLD_DEBUG;
    st.v = HOLD_DEBUG;
    if (sideload_native_inherited())
        printf("hold: verdict=debug (inherited from the previous image, native KIS)\n");
    else
        printf("hold: verdict=debug (inherited from the previous image)\n");
    record_summary("inherited");
}

enum hold_verdict dbg_hold_detect(void)
{
    struct hold_in start = {.plug_known = false};
    const char *why = "?";

    memset(&st, 0, sizeof st);
    cfg_resolve();
    hpm_arm_set_enabled(cfg.arm);
    tps6598x_foreach_hpm(is_hpm0, hpm0_status, NULL, true);
    /* The port controller's debug mux is armed before any host can see the port as a device: before the detector's gadget below, and on the inherited path too
     * (the previous image armed it, this one's USB core starts over). The arming never decides the verdict: whatever it says, the detection runs as before. */
    hpm_arm_boot();
    hold_diag("start", 0);
    if (sideload_hold_inherited()) { /* decided before the plug check, the gadget and the proxy loop: no gadget, no window to race */
        inherited_verdict();
        return hold_verdict;
    }
    st.v = HOLD_DARK;
    start.plug_known = st.plug_known;
    start.plug_present = st.plug_present;
    /* A debugusb that landed before the gadget: the port may already be native KIS, and dwc3 would never see a bus reset (read only, STATUS and 0x4d). */
    st.vdm = HOLD_VDM_ON && hpm_arm_debugusb_present();
    st.t_vdm = get_ticks();
    start.hpm_debugusb = st.vdm;
    if (hold_decide(&start, &st.v)) { /* a plug known to be absent, or a debugusb already in: no gadget at all */
        why = st.vdm ? "vdm_record_before_gadget" : "plug_absent";
        goto done;
    }
    if (usb_phy_bringup(DBG_PORT_DEFAULT) < 0 || !usb_iodev_init()) {
        printf("hold: usb%d gadget did not come up\n", DBG_PORT_DEFAULT);
        st.v = HOLD_DARK;
        st.gadget = 2;
        why = "gadget_failed";
        goto done;
    }
    st.gadget = 1;
    st.t0 = get_ticks();
    hold_diag("gadget-up", 0);
    uartproxy_idle = hold_idle;
    uartproxy_run(NULL);
    uartproxy_idle = NULL;
    if (!st.decided) {
        /* the loop ended by itself inside the window: a host spoke the proxy and the request was an exit (P_VECTOR): it is there */
        st.v = HOLD_DEBUG;
        why = "proxy_exit";
    } else if (st.vdm) {
        why = "vdm_record";
    } else if (st.v == HOLD_DEBUG) {
        why = st.hs_seen ? "bus_reset_and_dtr" : "bus_reset";
    } else if (st.reset_seen) {
        why = "reset_no_handshake";
    } else {
        why = "no_bus_reset_in_window";
    }
    hold_diag("verdict", since_up_ms());
done:
    if (HOLD_PLAIN_ON && st.reset_seen && !st.hs_seen && !st.vdm && st.v == HOLD_DARK)
        printf("hold: oblink: bus reset but no handshake in %u ms, dark\n", HOLD_HANDSHAKE_MS);
    hold_verdict = st.v;
    if (st.vdm)
        printf("hold: debugusb record seen (native host), verdict=debug\n");
    say_verdict(st.plug_known, st.plug_present, st.reset_seen, st.reset_ms, st.v);
    record_summary(why);
    usb_iodev_shutdown(); /* the m1n1 gadget is only the detector: the debug core brings its own KIS port up on the same controller */
    return hold_verdict;
}

#endif
