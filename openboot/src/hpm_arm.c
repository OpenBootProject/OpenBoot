/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Arms the debug mux of hpm0 and watches the port (hpm_arm.h). The rules and the text are hpm_arm_core.c, the register transport hpm_debug.c. */

#include "hpm_arm.h"
#include "boot_crumbs.h"
#include "ev_gate.h"
#include "hpm_arm_core.h"
#include "hpm_role_core.h"
#include "hold_ondemand.h"
#include "hpm_debug.h"
#include "string.h"
#include "ui.h"
#include "usb_reconnect.h"
#include "utils.h"

/*
 * "PACA" (AppleHPMARM::startSMCDelayUVDM: tell the SMC to delay UVDM handling while the AP arms) is an SMC key write, not a command to the port controller,
 * and is not sent from here: this tree's SMC layer boots the SMC's RTKit endpoint (smc_init) and waits for its replies without a bound, writes keys only as
 * four bytes (the kext writes PACA as one byte; a four-byte nV1D write failed from EL2 with 135), and its shutdown quiesces an RTKit the machine's power
 * management lives on. None of that belongs in the hold path before the debug gadget, where a hang is a boot that never offers a host a link.
 */

/* OB_HPM_ARM=0 (a make variable, openboot/Makefile; the default) builds an image that never sends the sequence: the port is only read, polled and logged. OB_HPM_ARM=1
 * sends it. The A/B for "does the arming itself disturb the link" (the lifeline-branch 4CC experiments coincided with link trouble; on the M5 the 4CC arming
 * timed out and the link got worse). */
#ifndef OB_HPM_ARM
#define OB_HPM_ARM 0
#endif

/* OB_HPM_ROLEFIX=1 (openboot/Makefile, the default): the role fix of hpm_role_core.h. The port comes up DFP or source with an Apple host on the cable (the M1 debug
 * host) and the poll sends the 4CC SWUF / SWSk the way the kext's roleSwap does. OB_HPM_ROLEFIX=0 leaves the roles to the attach (only reads). */
#ifndef OB_HPM_ROLEFIX
#define OB_HPM_ROLEFIX 0
#endif

#define HPM_NAME     "hpm0"
#define HPM_PAUSE_US 50   /* between two reads of the command register while a 4CC is polled (HPM_POLLS of them at most) */
#define HPM_LOG_MAX  64   /* `port changed` lines in a boot; later changes are counted, not printed */

/* Runtime form of OB_HPM_ARM (hpm_arm_set_enabled): the build's value until the hold's settings say otherwise, set before hpm_arm_boot. */
static bool g_arm_on = OB_HPM_ARM;

static struct hpm_chip g_chip;
static bool g_tried, g_open;
static int g_open_rc;

/* The VDM watch: 0x4f and 0x4d read at each poll, any change of the raw bytes is one console line and one screen line (read only). The screen side goes through an ev_gate
 * per register: lines inside the window are held back and come out as the newest one with `(+N more held back)`; the console prints every change. */
struct vdm_chan {
    u8 reg, len;
    struct hpm_vdm_watch w;
    struct ev_gate gate;
    char held_line[160];
    u32 read_fail;
    bool failing; /* the episode of failed reads that was already logged */
};
static struct vdm_chan g_vdm[2] = {{.reg = HPM_REG_VDM_RX, .len = HPM_VDM_RX_LEN}, {.reg = HPM_REG_VDM_MBOX, .len = HPM_VDM_MBOX_LEN}};

static struct hpm_watch g_watch;
static struct hpm_role g_role;
static struct hpm_port g_role_port; /* the port reading a pending role command was sent on */
static u32 g_next_poll_ms, g_fails;
static u32 g_polls, g_read_fail;

/* The screen's event log gets one line per change of the port, at most one in EV_GATE_MIN_MS; the changes held back are counted and the newest comes out as a summary. */
static struct ev_gate g_ev_gate;
static struct hpm_port g_held_prev, g_held_cur;
_Static_assert(UIL_INFO == 1 && UIL_WARN == 2 && UIL_ERROR == 3, "hpm_event_level returns the UI's levels");

static struct {
    u32 attempts, ok, failed;
    struct hpm_arm_result last;
    bool have_last;
    u32 boot_ms; /* when the boot arm ran */
} g_arm;

static u32 now_ms(void)
{
    return (u32)ticks_to_msecs(get_ticks());
}

static int io_read(void *ctx, u8 reg, u8 *buf, size_t len)
{
    (void)ctx;
    return hpm_reg_read(&g_chip, reg, buf, len) ? -1 : 0;
}

static int io_write(void *ctx, u8 reg, const u8 *buf, size_t len)
{
    (void)ctx;
    return hpm_reg_write(&g_chip, reg, buf, len) ? -1 : 0;
}

static void io_pause(void *ctx)
{
    (void)ctx;
    udelay(HPM_PAUSE_US);
}

static const struct hpm_io g_io = {io_read, io_write, io_pause, NULL};

static bool open_once(void)
{
    if (!g_tried) {
        g_tried = true;
        g_open_rc = hpm_chip_open(HPM_NAME, &g_chip);
        g_open = g_open_rc == 0;
    }
    return g_open;
}

/* One line in the screen's event log, source `hpm` (the console has its own lines for all of these). */
static void screen(enum ui_level lv, const char *text)
{
    ui_log(lv, "hpm", text);
}

/* The change of the port as one screen line (prefix `port `), rate-limited; held changes come out as a summary from hpm_arm_poll. */
static void screen_change(const struct hpm_port *prev, const struct hpm_port *cur, u32 now)
{
    char line[160];

    if (!ev_gate_admit(&g_ev_gate, now)) {
        g_held_prev = *prev;
        g_held_cur = *cur;
        return;
    }
    memcpy(line, "port ", 5);
    hpm_fmt_event(line + 5, sizeof line - 5, prev, cur);
    screen((enum ui_level)hpm_event_level(prev, cur), line);
}

static void screen_held(u32 now)
{
    char line[160];
    size_t w;
    u32 held = ev_gate_due(&g_ev_gate, now);

    if (!held)
        return;
    memcpy(line, "port ", 5);
    hpm_fmt_event(line + 5, sizeof line - 5, &g_held_prev, &g_held_cur);
    w = strlen(line);
    if (held > 1 && w < sizeof line)
        snprintf(line + w, sizeof line - w, " (+%u more held back)", held - 1);
    screen((enum ui_level)hpm_event_level(&g_held_prev, &g_held_cur), line);
}

/* The sequence, the read-back, one console line (and, when the screen is up, one screen line). Returns the read-back through *p when it could be read. */
static bool arm_now(struct hpm_port *p, bool on_screen)
{
    struct hpm_arm_result r;
    u8 bad;
    char line[200];
    bool have;

    if (!g_arm_on) {
        have = hpm_sample(&g_io, p, &bad) == 0;
        printf("hpm: debug mux not armed: OB_HPM_ARM=0 (build default or ob-hold setting), the port is only read\n");
        return have;
    }
    g_arm.attempts++;
    hpm_arm_run(&g_io, &r);
    have = hpm_sample(&g_io, p, &bad) == 0;
    hpm_fmt_arm(line, sizeof line, &r, have ? p : NULL);
    printf("%s\n", line);
    if (on_screen)
        screen(r.rc ? UIL_ERROR : UIL_INFO, line + 5); /* the console line starts with `hpm: ` */
    if (r.rc)
        g_arm.failed++;
    else
        g_arm.ok++;
    g_arm.last = r;
    g_arm.have_last = true;
    return have;
}

static void vdm_emit(struct vdm_chan *c, const char *text, u32 now)
{
    printf("hpm: %s\n", text);
    if (ev_gate_admit(&c->gate, now)) {
        screen(UIL_INFO, text);
        return;
    }
    snprintf(c->held_line, sizeof c->held_line, "%s", text); /* the newest held line */
}

/* A window that passed with lines held back: the newest of them with the count (the console already printed all of them). */
static void vdm_held(struct vdm_chan *c, u32 now)
{
    char line[200];
    u32 held = ev_gate_due(&c->gate, now);

    if (!held)
        return;
    if (held > 1)
        snprintf(line, sizeof line, "%s (+%u more held back)", c->held_line, held - 1);
    else
        snprintf(line, sizeof line, "%s", c->held_line);
    screen(UIL_INFO, line);
}

/* One read of each VDM register; reads only. A failed read is counted and logged once per episode. */
static void vdm_poll(u32 now, bool plug)
{
    for (size_t i = 0; i < 2; i++) {
        struct vdm_chan *c = &g_vdm[i];
        u8 raw[HPM_VDM_MAX];
        char text[160];
        enum hpm_vdm_ev ev;
        int rc = hpm_reg_read(&g_chip, c->reg, raw, c->len);

        vdm_held(c, now);
        if (rc) {
            c->read_fail++;
            if (!c->failing) {
                c->failing = true;
                snprintf(text, sizeof text, "vdm reg 0x%02x read failed (rc %d), counted, not logged again until it reads", c->reg, rc);
                printf("hpm: %s\n", text);
                screen(UIL_WARN, text);
            }
            continue;
        }
        c->failing = false;
        ev = hpm_vdm_step(&c->w, raw, c->len);
        if (ev == HPM_VDM_NONE)
            continue;
        hpm_fmt_vdm_event(text, sizeof text, c->reg, raw, c->len, ev == HPM_VDM_BASELINE);
        vdm_emit(c, text, now);
        if (plug && ev == HPM_VDM_CHANGED) /* the role fix's partner evidence: a Discover Identity ACK, or a VDM with Apple's VID (hpm_role_core.h) */
            hpm_role_rx(&g_role, raw, c->len);
        if (c->reg == HPM_REG_VDM_MBOX) { /* the debug-USB VDM lands in 0x4d: in a dark boot it asks for the debug core (hold_ondemand.h, a note only: the start runs in the main loop), */
            hold_ondemand_vdm_seen(ev, hpm_vdm_tag(raw, c->len), plug);
            usb_reconnect_vdm_seen(ev, hpm_vdm_tag(raw, c->len)); /* a new one asks a running debug core for one reconnect (usb_reconnect_core.h) */
        }
    }
}

#define HPM_TICK_WATCH_MS 500

bool hpm_arm_tick_watch(void)
{
    static struct hpm_tick_watch tw;
    static u32 busy;
    static u64 next_ms;
    u8 raw[HPM_VDM_MAX];
    u64 now;

    if (__atomic_load_n(&tw.latched, __ATOMIC_ACQUIRE))
        return true;
    if (!g_open)
        return false;
    now = ticks_to_msecs(get_ticks());
    if (now < __atomic_load_n(&next_ms, __ATOMIC_RELAXED) || __atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE))
        return false;
    __atomic_store_n(&next_ms, now + HPM_TICK_WATCH_MS, __ATOMIC_RELAXED);
    if (!hpm_reg_read(&g_chip, HPM_REG_VDM_MBOX, raw, HPM_VDM_MBOX_LEN))
        hpm_tick_watch_step(&tw, raw, HPM_VDM_MBOX_LEN);
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
    return __atomic_load_n(&tw.latched, __ATOMIC_ACQUIRE);
}

void hpm_arm_boot(void)
{
    struct hpm_port p, prev;
    u32 t;

    if (!open_once()) {
        printf("hpm: debug mux not armed: %s did not open (rc %d)\n", HPM_NAME, g_open_rc);
        return;
    }
    t = now_ms();
    g_arm.boot_ms = t;
    hpm_watch_armed(&g_watch, t);
    if (arm_now(&p, false)) /* the screen is not up yet */
        hpm_watch_step(&g_watch, &p, now_ms(), &prev); /* the state after the arm is the baseline of the watch */
    g_next_poll_ms = hpm_poll_next(now_ms(), 0);
}

void hpm_arm_set_enabled(bool on)
{
    g_arm_on = on;
}

/* One read-only line for the hold's diagnostics: STATUS 0x1a (5 bytes), DATA_STATUS 0x5f (5), MODE 0x03 (4, text) and the VDM mailbox 0x4d (9). A failed read says ?. */
int hpm_arm_snapshot(char *buf, size_t cap)
{
    u8 st[5], ds[5], mode[4], vm[HPM_VDM_MBOX_LEN];
    size_t n = 0;

    if (cap < 128) /* the line is at most about 70 characters; a smaller buffer gets nothing (no size arithmetic below can wrap) */
        return 0;
    if (!g_open)
        return snprintf(buf, cap, "hpm0=closed(rc %d)", g_open_rc);
    n += snprintf(buf + n, cap - n, "st=");
    if (hpm_reg_read(&g_chip, HPM_REG_STATUS, st, sizeof st))
        n += snprintf(buf + n, cap - n, "?");
    else
        for (u32 i = 0; i < sizeof st && n < cap; i++)
            n += snprintf(buf + n, cap - n, "%02x", st[i]);
    n += snprintf(buf + n, cap - n, " ds=");
    if (hpm_reg_read(&g_chip, HPM_REG_DATA_STATUS, ds, sizeof ds))
        n += snprintf(buf + n, cap - n, "?");
    else
        for (u32 i = 0; i < sizeof ds && n < cap; i++)
            n += snprintf(buf + n, cap - n, "%02x", ds[i]);
    n += snprintf(buf + n, cap - n, " mode=");
    if (hpm_reg_read(&g_chip, HPM_REG_MODE, mode, sizeof mode))
        n += snprintf(buf + n, cap - n, "?");
    else
        n += snprintf(buf + n, cap - n, "%c%c%c%c", mode[0] >= 32 && mode[0] < 127 ? mode[0] : '.', mode[1] >= 32 && mode[1] < 127 ? mode[1] : '.', mode[2] >= 32 && mode[2] < 127 ? mode[2] : '.', mode[3] >= 32 && mode[3] < 127 ? mode[3] : '.');
    n += snprintf(buf + n, cap - n, " vdm4d=");
    if (hpm_reg_read(&g_chip, HPM_REG_VDM_MBOX, vm, sizeof vm))
        n += snprintf(buf + n, cap - n, "?");
    else
        for (u32 i = 0; i < sizeof vm && n < cap; i++)
            n += snprintf(buf + n, cap - n, "%02x", vm[i]);
    return (int)n;
}

bool hpm_arm_is_open(void)
{
    return g_open;
}

bool hpm_arm_debugusb_present(void)
{
    u8 st[5], raw[HPM_VDM_MAX];

    if (!g_open || hpm_reg_read(&g_chip, HPM_REG_STATUS, st, sizeof st) || hpm_reg_read(&g_chip, HPM_REG_VDM_MBOX, raw, HPM_VDM_MBOX_LEN))
        return false;
    return hpm_debugusb_record(st, sizeof st, raw, HPM_VDM_MBOX_LEN);
}

/* The deaf-boot trace (hpm_arm_core.h): one line every HPM_TRACE_MS for the first HPM_TRACE_MAX lines of a boot, read only. It runs on its own schedule, ahead of the
 * poll's early returns, so an unreadable chip is traced too (the line says which register failed). */
static void trace_poll(u32 now)
{
    static u32 count, next_ms, t0;
    struct hpm_trace t = {0};
    struct hpm_port p;
    char line[300];
    u8 bad = 0, ps = 0, iv[HPM_INT_EVENT_LEN] = {0};

    t.n = hpm_trace_due(count, now, next_ms);
    if (!t.n)
        return;
    if (!count)
        t0 = now;
    count++;
    next_ms = now + HPM_TRACE_MS;
    t.t_ms = now - t0;
    t.port_ok = hpm_sample(&g_io, &p, &bad) == 0;
    if (t.port_ok)
        t.port = p;
    else
        t.bad_reg = bad;
    t.pwr_ok = io_read(NULL, HPM_REG_POWER_STATE, &ps, 1) == 0;
    t.pwr = ps;
    t.int_ok = io_read(NULL, HPM_REG_INT_EVENT, iv, sizeof iv) == 0;
    if (t.int_ok)
        memcpy(t.intev, iv, sizeof iv);
    t.crumb_ok = boot_crumbs_pmu(&t.boot_stage, &t.error_count, &t.error_stage);
    hpm_fmt_trace(line, sizeof line, &t);
    printf("%s\n", line); /* the console, and with it the lifeline ring: a deaf boot's trace survives the reset that follows it */
}

/* The role fix (hpm_role_core.h). Every attach gets one `hpm: role: attach #N` line, every command a `sent` line and an outcome line; all of them go to the console and
 * to the screen's log (the screen cuts a line at UI_LOG_MSG characters, so each line starts with what matters). */
static void role_say(enum ui_level lv, const char *line)
{
    printf("%s\n", line);
    screen(lv, line + 5); /* the console line starts with `hpm: ` */
}

/* A role command is in the mailbox: reg 0x08 is read every HPM_ROLE_CMD_POLL_MS and nothing else of the chip is touched until the command ends (the kext holds its gate
 * for the whole of atomic4CC). True while it is still running. */
static bool role_pending(u32 now)
{
    static u32 next_check_ms, last_claim;
    static int last_rc;
    char line[400];
    u32 claim = 0, ms;
    u8 result = 0xff;
    int rc;
    enum hpm_role_act a;

    if (!OB_HPM_ROLEFIX || g_role.pending == HPM_ROLE_NONE)
        return false;
    if ((s32)(now - next_check_ms) < 0)
        return true;
    next_check_ms = now + HPM_ROLE_CMD_POLL_MS;
    rc = hpm_cc_check(&g_io, &claim);
    if (rc != HPM_E_IO)
        last_claim = claim;
    if (rc == HPM_E_PENDING || rc == HPM_E_IO) {
        u32 after = 0;

        last_rc = rc;
        if (!hpm_role_cmd_expired(&g_role, now))
            return true;
        hpm_cc_abort(&g_io, &after);
        rc = last_rc == HPM_E_IO ? HPM_E_IO : HPM_E_TIMEOUT;
    } else if (rc == HPM_OK && hpm_reg_read(&g_chip, HPM_REG_DATA, &result, 1)) {
        rc = HPM_E_IO; /* the command ran, its reply byte could not be read */
    }
    ms = now - g_role.pending_ms;
    a = hpm_role_done(&g_role, rc, result, now);
    hpm_role_fmt(line, sizeof line, 1, a, &g_role, &g_role_port, rc, result, ms, last_claim);
    role_say(rc == HPM_OK && result == 0 ? UIL_INFO : UIL_WARN, line);
    return false;
}

/* Starts one command of the ladder: the `sent` line, the payload and the opcode. The outcome line comes from role_pending, or from here when nothing could be written. */
static void role_send(enum hpm_role_act a, const struct hpm_port *cur)
{
    static const u8 zero[1] = {0}; /* roleSwap's one payload byte */
    u8 scfg[HPM_SCFG_LEN];
    const u8 *data = zero;
    u8 len = sizeof zero;
    char line[400];
    u32 claim = 0;
    int rc;

    if (a == HPM_ROLE_SCFG_OFF || a == HPM_ROLE_SCFG_SINK || a == HPM_ROLE_SCFG_RESTORE) {
        hpm_role_scfg(scfg, g_role.cfg, a);
        data = scfg;
        len = sizeof scfg;
    }
    hpm_role_fmt(line, sizeof line, 0, a, &g_role, cur, 0, 0, 0, 0);
    role_say(UIL_INFO, line);
    g_role_port = *cur;
    rc = hpm_cc_begin(&g_io, hpm_role_op(a), data, len, &claim);
    hpm_role_issued(&g_role, a, rc, now_ms());
    if (rc) {
        hpm_role_fmt(line, sizeof line, 1, a, &g_role, cur, rc, 0xff, 0, claim);
        role_say(UIL_WARN, line);
    }
}

/* Once per boot, at the first wrong-role attach, read only: the ten bytes of reg 0x28 that step b's SCfg is built from. They sit at byte 0x2e, past one SPMI read, so the
 * window offset is checked first on the register's first 16 bytes (bytes 8..15 read both ways have to agree). */
static void role_read_cfg(void)
{
    u8 a[16] = {0}, b[8] = {0}, cfg[HPM_PORT_CFG_LEN] = {0}, r29[8] = {0};
    char hx[33], line[200];
    bool flat = true;
    int rc = hpm_reg_read(&g_chip, HPM_REG_PORT_CFG, a, sizeof a);

    for (size_t i = 1; i < sizeof a; i++)
        flat = flat && a[i] == a[0];
    if (!rc && hpm_reg_read_at(&g_chip, HPM_REG_PORT_CFG, 8, b, sizeof b))
        rc = -10;
    if (!rc && (flat || memcmp(a + 8, b, sizeof b)))
        rc = -11; /* the offset read does not return the register's bytes: nothing is built on it */
    if (!rc && hpm_reg_read_at(&g_chip, HPM_REG_PORT_CFG, HPM_PORT_CFG_OFF, cfg, sizeof cfg))
        rc = -12;
    hpm_role_cfg(&g_role, rc, cfg);
    hpm_fmt_hex(hx, sizeof hx, a, sizeof a);
    printf("hpm: role: reg 0x28 raw=%s\n", hx);
    if (!hpm_reg_read(&g_chip, 0x29, r29, sizeof r29)) {
        hpm_fmt_hex(hx, sizeof hx, r29, sizeof r29);
        printf("hpm: role: reg 0x29 raw=%s\n", hx);
    }
    hpm_fmt_hex(hx, sizeof hx, cfg, sizeof cfg);
    snprintf(line, sizeof line, "hpm: role: step b %s: port cfg 0x28+0x2e=%s rc=%d (%s)", g_role.cfg_ok ? "ready" : "OFF for this boot", hx, rc,
             rc ? "unreadable" : g_role.cfg_ok ? "dual role" : "not the expected dual-role value");
    role_say(g_role.cfg_ok ? UIL_INFO : UIL_WARN, line);
}

void hpm_arm_leave_hold(void)
{
    char line[400];
    u8 scfg[HPM_SCFG_LEN], result = 0xff;
    u32 claim = 0, t0;
    int rc;

    if (!OB_HPM_ROLEFIX || !g_open)
        return;
    for (t0 = now_ms(); g_role.pending != HPM_ROLE_NONE && now_ms() - t0 < HPM_ROLE_CMD_MS + 100;) { /* a command that is running ends first */
        role_pending(now_ms());
        udelay(1000);
    }
    if (!hpm_role_leave_hold(&g_role))
        return;
    hpm_role_scfg(scfg, g_role.cfg, HPM_ROLE_SCFG_RESTORE);
    rc = hpm_cc_begin(&g_io, "SCfg", scfg, sizeof scfg, &claim);
    for (t0 = now_ms(); !rc;) {
        rc = hpm_cc_check(&g_io, &claim);
        if (rc != HPM_E_PENDING)
            break;
        rc = 0;
        if (now_ms() - t0 >= HPM_ROLE_CMD_MS) {
            hpm_cc_abort(&g_io, &claim);
            rc = HPM_E_TIMEOUT;
            break;
        }
        udelay(5000);
    }
    if (!rc && hpm_reg_read(&g_chip, HPM_REG_DATA, &result, 1))
        rc = HPM_E_IO;
    hpm_role_restored(&g_role, !rc && result == 0);
    snprintf(line, sizeof line, "hpm: role: step b: SCfg restore before the OS start rc=%d %s result=0x%02x: %s", rc, hpm_rc_name(rc), result,
             !rc && result == 0 ? "original port configuration is back" : "RESTORE FAILED, the port configuration may be left changed");
    role_say(!rc && result == 0 ? UIL_INFO : UIL_ERROR, line);
}

/* One decision per poll: the partner evidence (reg 0x48, read only), the attach line, at most one command started. */
static void role_poll(const struct hpm_port *cur, u32 now)
{
    enum hpm_role_act a;
    char line[400];
    bool act;

    if (!OB_HPM_ROLEFIX)
        return;
    if (hpm_role_want_identity(&g_role, cur)) {
        u8 id[HPM_RX_IDENTITY_LEN] = {0};
        char hx[2 * HPM_RX_IDENTITY_LEN + 1];
        bool had = g_role.id_valid;
        int rc = hpm_reg_read(&g_chip, HPM_REG_RX_IDENTITY, id, sizeof id);

        hpm_role_identity(&g_role, rc, id, sizeof id);
        if (g_role.id_valid != had || g_role.id_reads == 1 || g_role.id_reads == HPM_ROLE_ID_READS) { /* the console keeps the raw bytes: first, last and the one that held an identity */
            hpm_fmt_hex(hx, sizeof hx, id, sizeof id);
            printf("hpm: role: 0x48 read #%u rc=%d raw=%s (%s)\n", g_role.id_reads, rc, hx, hpm_role_text(cur));
        }
    }
    a = hpm_role_step(&g_role, cur, now);
    if (hpm_role_attach_line(&g_role, cur, now, line, sizeof line, &act)) {
        struct hpm_role_bits b;

        hpm_role_bits(cur, &b);
        role_say(b.dfp || b.source || !b.consistent ? UIL_WARN : UIL_INFO, line);
        if (!g_role.have_cfg && (b.dfp || b.source))
            role_read_cfg();
    }
    if (a == HPM_ROLE_SWUF || a == HPM_ROLE_SWSK || a == HPM_ROLE_SCFG_OFF || a == HPM_ROLE_SCFG_SINK || a == HPM_ROLE_SCFG_RESTORE) {
        role_send(a, cur);
    } else if (a == HPM_ROLE_GAVE_UP) {
        hpm_role_fmt(line, sizeof line, 2, a, &g_role, cur, 0, 0, 0, 0);
        role_say(UIL_WARN, line);
    } else if (hpm_role_fixed_now(&g_role, cur)) {
        hpm_role_fmt(line, sizeof line, 3, a, &g_role, cur, 0, 0, 0, 0);
        role_say(UIL_INFO, line);
    }
}

void hpm_arm_poll(void)
{
    struct hpm_port cur, prev;
    char diff[120], flags[48], line[300];
    u32 now;
    u8 bad;
    enum hpm_act act;

    if (!g_open)
        return;
    now = now_ms();
    if (role_pending(now))
        return;
    trace_poll(now);
    if (!hpm_poll_due(now, g_next_poll_ms))
        return;
    g_polls++;
    if (hpm_sample(&g_io, &cur, &bad)) {
        g_read_fail++;
        if (++g_fails == 1) {
            printf("hpm: %s poll: reading reg 0x%02x failed, waking it\n", HPM_NAME, bad);
            snprintf(line, sizeof line, "port unreadable: reg 0x%02x failed, waking it", bad);
            screen(UIL_WARN, line);
            hpm_chip_wake(&g_chip);
        }
        g_next_poll_ms = hpm_poll_next(now, g_fails);
        return;
    }
    if (g_fails) {
        printf("hpm: %s readable again after %u failed polls\n", HPM_NAME, g_fails);
        snprintf(line, sizeof line, "port readable again after %u failed polls", g_fails);
        screen(UIL_INFO, line);
    }
    g_fails = 0;
    g_next_poll_ms = hpm_poll_next(now, 0);

    screen_held(now);
    {
        struct hpm_fields f;

        hpm_decode(&cur, &f);
        vdm_poll(now, f.plug);
    }
    role_poll(&cur, now);
    act = hpm_watch_step(&g_watch, &cur, now, &prev);
    if (act == HPM_ACT_NONE)
        return;
    if (!hpm_port_equal(&prev, &cur)) {
        screen_change(&prev, &cur, now);
        usb_reconnect_port_changed(&prev, &cur); /* a Type-C re-attach while the debug link is not a live session: one reconnect request (usb_reconnect_core.h) */
    }
    hpm_fmt_diff(diff, sizeof diff, &prev, &cur);
    hpm_fmt_flags(flags, sizeof flags, &cur);
    if (act == HPM_ACT_CHANGED) {
        if (g_watch.changes <= HPM_LOG_MAX)
            printf("hpm: port changed (%s; now %s)\n", diff, flags);
        else if (g_watch.changes == HPM_LOG_MAX + 1)
            printf("hpm: port changes are counted from here, not printed (`hpm` shows the count)\n");
        return;
    }
    /* the change itself was printed when it came; now the port has been CC only for the settle time: the line says which state that is */
    hpm_fmt_port(diff, sizeof diff, &cur, false);
    snprintf(line, sizeof line, "hpm: port changed (%s; %s; CC only for %u ms) -> re-armed", diff, flags, hpm_watch_cc_ms(&g_watch, now));
    printf("%s\n", line);
    snprintf(line, sizeof line, "port CC-only for %u ms, %s (#%u)", hpm_watch_cc_ms(&g_watch, now), g_arm_on ? "arming again" : "not armed (OB_HPM_ARM=0)",
             g_watch.rearms);
    screen(UIL_WARN, line);
    arm_now(&cur, true);
}

/* One register of `hpm vdm`: `hpm vdm: 0x<reg> <label>=<hex>` or `... rc=<n>`; the caller appends the decode. Returns the bytes read through raw (len), 0 or -1. */
static int vdm_read(u8 reg, u8 *raw, size_t len, char *buf, size_t max, int *n)
{
    int rc = hpm_reg_read(&g_chip, reg, raw, len);

    if (rc) {
        *n += snprintf(buf + *n, max - *n, "hpm vdm: 0x%02x read%u failed rc=%d\n", reg, (u32)len, rc);
        return -1;
    }
    return 0;
}

int hpm_arm_vdm(char *buf, size_t max)
{
    static const struct {
        u8 reg;
        u8 len;
    } plain[] = {{0x4e, 9}, {0x14, 11}, {HPM_REG_MODE, 4}, {HPM_REG_STATUS, 5}};
    u8 raw[16];
    char hx[40], dec[96];
    int n = 0;

    buf[0] = 0;
    if (!open_once()) {
        snprintf(buf, max, "hpm vdm: %s unavailable: did not open (rc %d)\n", HPM_NAME, g_open_rc);
        return -1;
    }
    /* 0x4f: a 1-byte read (the length/first byte) and a 9-byte read, then the decode of the 9 bytes; reads only */
    if (!vdm_read(0x4f, raw, 1, buf, max, &n)) {
        u8 first = raw[0];

        if (!vdm_read(0x4f, raw, 9, buf, max, &n)) {
            hpm_fmt_hex(hx, sizeof hx, raw, 9);
            hpm_fmt_vdm_rx(dec, sizeof dec, raw, 9);
            n += snprintf(buf + n, max - n, "hpm vdm: 0x4f len=%02x raw=%s %s\n", first, hx, dec);
        }
    }
    /* 0x4d: the received SVDM lands here (hardware 2026-11-13): 9 bytes in 0x4f's layout, the same decode and tag */
    if (!vdm_read(HPM_REG_VDM_MBOX, raw, HPM_VDM_MBOX_LEN, buf, max, &n)) {
        const char *tag = hpm_vdm_tag(raw, HPM_VDM_MBOX_LEN);

        hpm_fmt_hex(hx, sizeof hx, raw, HPM_VDM_MBOX_LEN);
        hpm_fmt_vdm_rx(dec, sizeof dec, raw, HPM_VDM_MBOX_LEN);
        n += snprintf(buf + n, max - n, "hpm vdm: 0x4d raw=%s %s%s%s%s\n", hx, dec, tag ? " (" : "", tag ? tag : "", tag ? ")" : "");
    }
    for (size_t i = 0; i < sizeof plain / sizeof plain[0] && n >= 0 && (size_t)n < max; i++) {
        if (vdm_read(plain[i].reg, raw, plain[i].len, buf, max, &n))
            continue;
        hpm_fmt_hex(hx, sizeof hx, raw, plain[i].len);
        dec[0] = 0;
        if (plain[i].reg == HPM_REG_MODE)
            snprintf(dec, sizeof dec, " mode=%c%c%c%c", raw[0] >= 32 && raw[0] < 127 ? raw[0] : '.', raw[1] >= 32 && raw[1] < 127 ? raw[1] : '.',
                     raw[2] >= 32 && raw[2] < 127 ? raw[2] : '.', raw[3] >= 32 && raw[3] < 127 ? raw[3] : '.');
        n += snprintf(buf + n, max - n, "hpm vdm: 0x%02x raw=%s%s\n", plain[i].reg, hx, dec);
    }
    return 0;
}

int hpm_arm_show(char *buf, size_t max)
{
    struct hpm_port p;
    u8 bad, ps = 0xff;
    u8 claim[4] = {0};
    char port[160];
    int n, rc = 0;
    size_t seqn;
    const struct hpm_step *seq = hpm_arm_steps(&seqn);

    if (!open_once()) {
        n = snprintf(buf, max, "hpm: %s unavailable: did not open (rc %d)\n", HPM_NAME, g_open_rc);
        rc = -1;
    } else if (hpm_sample(&g_io, &p, &bad)) {
        n = snprintf(buf, max, "hpm: %s unreadable: reg 0x%02x failed\n", HPM_NAME, bad);
        rc = -1;
    } else {
        io_read(NULL, HPM_REG_POWER_STATE, &ps, 1);
        io_read(NULL, HPM_REG_CMD, claim, 4);
        hpm_fmt_port(port, sizeof port, &p, true);
        n = snprintf(buf, max, "hpm: %s %s power_state=0x%02x claim=%02x%02x%02x%02x cc_only=%d\n", HPM_NAME, port, ps, claim[0], claim[1], claim[2], claim[3],
                     hpm_port_cc_only(&p));
    }
    if (n < 0 || (size_t)n >= max)
        return rc;
    n += snprintf(buf + n, max - n, "hpm: arm%s attempts=%u ok=%u failed=%u", OB_HPM_ARM ? "" : " (OB_HPM_ARM=0: never sent)", g_arm.attempts, g_arm.ok, g_arm.failed);
    if (g_arm.have_last && g_arm.last.rc)
        n += snprintf(buf + n, max - n, " last_fail=%s rc=%d %s claim=0x%08x", g_arm.last.cmd ? g_arm.last.cmd : "?", g_arm.last.rc, hpm_rc_name(g_arm.last.rc),
                      g_arm.last.claim);
    else if (g_arm.have_last)
        n += snprintf(buf + n, max - n, " last=ok");
    if (n < 0 || (size_t)n >= max)
        return rc;
    n += snprintf(buf + n, max - n, " | rearms=%u changes=%u polls=%u read_fail=%u cc_ms=%u boot_arm_at=%ums\n", g_watch.rearms, g_watch.changes, g_polls,
                  g_read_fail, hpm_watch_cc_ms(&g_watch, now_ms()), g_arm.boot_ms);
    if (n < 0 || (size_t)n >= max)
        return rc;
    n += snprintf(buf + n, max - n, "hpm: vdm watch rx(0x4f) changes=%u read_fail=%u, rx(0x4d) changes=%u read_fail=%u (read only)\n", g_vdm[0].w.changes,
                  g_vdm[0].read_fail, g_vdm[1].w.changes, g_vdm[1].read_fail);
    if (n < 0 || (size_t)n >= max)
        return rc;
    {
        char partner[96];

        hpm_role_fmt_partner(partner, sizeof partner, &g_role);
        n += snprintf(buf + n, max - n,
                      "hpm: role fix%s attaches=%u cmds=%u (max %u/attach, %u/boot) swuf_ok=%u swsk_ok=%u waited=%u refused=%u notcmd=%u failed=%u fixed=%u no_swuf=%d no_swsk=%d "
                      "forced=%u/%u scfg=%u phase=%d cfg_ok=%d no_force=%d dirty=%d restore_fail=%u pending=%s partner %s\n",
                      OB_HPM_ROLEFIX ? "" : " (OB_HPM_ROLEFIX=0: never sent)", g_role.attaches, g_role.cmds, HPM_ROLE_TRIES, HPM_ROLE_BOOT_MAX, g_role.swuf_ok, g_role.swsk_ok,
                      g_role.waited, g_role.refused, g_role.unknown_cmd, g_role.failed, g_role.fixed, g_role.no_swuf, g_role.no_swsk,
                      g_role.forced, HPM_ROLE_FORCE_MAX, g_role.scfg_cmds, g_role.phase, g_role.cfg_ok, g_role.no_force, g_role.cfg_dirty, g_role.restore_fail,
                      hpm_role_op(g_role.pending) ? hpm_role_op(g_role.pending) : "-", partner);
    }
    if (n < 0 || (size_t)n >= max)
        return rc;
    n += hold_ondemand_show(buf + n, max - n);
    if (n < 0 || (size_t)n >= max)
        return rc;
    n += snprintf(buf + n, max - n, "hpm: sequence");
    for (size_t i = 0; i < seqn && n >= 0 && (size_t)n < max; i++) {
        if (seq[i].len)
            n += snprintf(buf + n, max - n, " %s(0x%02x)", seq[i].name, seq[i].data[0]);
        else
            n += snprintf(buf + n, max - n, " %s", seq[i].name);
    }
    if (n >= 0 && (size_t)n < max)
        n += snprintf(buf + n, max - n, ", PACA not sent (SMC key); writes only 0x08 and 0x09, never 0x18\n");
    if (n >= 0 && (size_t)n < max)
        boot_crumbs_text(buf + n, max - n);
    return rc;
}
