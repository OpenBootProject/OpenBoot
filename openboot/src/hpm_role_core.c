/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The debug port's role fix, pure half (hpm_role_core.h): the role decode, the partner evidence, the per-attach schedule and the console text. */

#include "hpm_role_core.h"
#include <stdio.h>
#include <string.h>

static u32 le32(const u8 *b)
{
    return (u32)b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24;
}

static bool before(u32 now, u32 t)
{
    return (s32)(now - t) < 0;
}

void hpm_role_bits(const struct hpm_port *p, struct hpm_role_bits *r)
{
    u8 s = p->status[0];
    bool ufp = p->data[0] & 0x80;

    r->plug = s & 0x01;
    r->conn = p->data[0] & 0x01;
    r->source = s & 0x20;
    r->dfp = s & 0x40;
    /* STATUS bit 6 and DATA_STATUS bit 7 are two views of the data role: they agree in every sample of the 2026-11-18/19 logs (1db60c1000/9300009000 and
     * 0db20c1000/9100809800 UFP, fd82821000/1300009000 and ef82821000/1100809600 DFP). With no data connection only STATUS counts. */
    r->consistent = !r->conn || r->dfp == !ufp;
}

bool hpm_role_id_apple_host(u32 h)
{
    return (h & 0xffff) == 0x05ac && (h >> 31 & 1);
}

void hpm_role_init(struct hpm_role *s)
{
    memset(s, 0, sizeof *s);
}

static void forget_partner(struct hpm_role *s)
{
    s->id_valid = s->apple_vdm = false;
    s->id_header = s->vdm_w0 = 0;
    s->pid = 0;
}

void hpm_role_identity(struct hpm_role *s, int rc, const u8 *raw, size_t len)
{
    u32 h;

    s->id_reads++;
    s->id_rc = rc;
    s->id_n = 0;
    if (rc || !raw || len < 5)
        return;
    s->id_n = raw[0] & 7;
    h = le32(raw + 1);
    if (!s->id_n || !h)
        return;
    s->id_valid = true;
    s->id_header = h;
    s->pid = s->id_n >= 3 && len >= 13 ? (u16)(raw[11] | raw[12] << 8) : 0; /* the Product VDO's upper half, as getRXSOPData takes it */
}

void hpm_role_rx(struct hpm_role *s, const u8 *raw, size_t len)
{
    u32 w0, n;

    if (!raw || len < 5 || (raw[0] >> 3 & 3)) /* SOP only: a cable's answers say nothing about the partner */
        return;
    n = raw[0] & 7;
    if (!n)
        return;
    w0 = le32(raw + 1);
    if (n >= 2 && len >= 9 && (w0 & 0xffff80df) == 0xff008041) { /* SVID 0xff00, structured, ACK, Discover Identity: w1 is the partner's ID Header */
        s->id_valid = true;
        s->id_header = le32(raw + 5);
        return;
    }
    if (w0 >> 16 == 0x05ac) {
        s->apple_vdm = true;
        s->vdm_w0 = w0;
    }
}

enum hpm_role_partner hpm_role_partner(const struct hpm_role *s)
{
    if (s->id_valid)
        return hpm_role_id_apple_host(s->id_header) ? HPM_PARTNER_APPLE_HOST : HPM_PARTNER_OTHER;
    return s->apple_vdm ? HPM_PARTNER_APPLE_VDM : HPM_PARTNER_UNKNOWN;
}

bool hpm_role_want_identity(const struct hpm_role *s, const struct hpm_port *p)
{
    struct hpm_role_bits b;

    hpm_role_bits(p, &b);
    return b.plug && b.conn && b.consistent && (b.dfp || b.source) && !s->id_valid && s->id_reads < HPM_ROLE_ID_READS && s->pending == HPM_ROLE_NONE;
}

static bool op_closed(const struct hpm_role *s, enum hpm_role_act want)
{
    return want == HPM_ROLE_SWUF ? s->no_swuf || s->stop_swuf : s->no_swsk || s->stop_swsk;
}

void hpm_role_cfg(struct hpm_role *s, int rc, const u8 *cfg)
{
    s->have_cfg = true;
    s->cfg_ok = false;
    if (rc || !cfg) {
        s->no_force = true;
        return;
    }
    memcpy(s->cfg, cfg, HPM_PORT_CFG_LEN);
    s->cfg_ok = (cfg[0] & 3) == 2; /* "dual role" where the kext writes 3 for "disabled": the field is where step b expects it */
    if (!s->cfg_ok)
        s->no_force = true;
}

void hpm_role_scfg(u8 out[HPM_SCFG_LEN], const u8 cfg[HPM_PORT_CFG_LEN], enum hpm_role_act a)
{
    static const u8 at[4] = {0, 2, 6, 8}; /* the low bytes of the four words */

    out[0] = 0xee;
    memcpy(out + 1, cfg, 4);
    out[5] = 0xf4;
    memcpy(out + 6, cfg + 6, 4);
    out[10] = 0xff;
    for (int i = 0; i < 4; i++) {
        u8 *b = &out[at[i] < 4 ? 1 + at[i] : at[i]];

        if (a == HPM_ROLE_SCFG_OFF)
            *b = (*b & 0x7c) | 3; /* disablePort(true), byte for byte */
        else if (a == HPM_ROLE_SCFG_SINK && (*b & 3) == 2)
            *b &= (u8)~3; /* dual role -> sink only; a word that is not "dual role" is left as it is */
    }
}

bool hpm_role_leave_hold(struct hpm_role *s)
{
    s->hold_over = true;
    return s->cfg_dirty;
}

void hpm_role_restored(struct hpm_role *s, bool ok)
{
    s->pending = HPM_ROLE_NONE;
    s->phase = HPM_FORCE_IDLE;
    s->scfg_cmds++;
    if (ok) {
        s->cfg_dirty = false;
    } else {
        s->restore_fail++;
        s->no_force = true;
    }
}

/* Step b between its commands: the port detaches and attaches again while this runs. */
static enum hpm_role_act force_step(struct hpm_role *s, const struct hpm_role_bits *b, u32 now_ms)
{
    bool good = b->plug && b->conn && b->consistent && !b->dfp && !b->source;

    switch (s->phase) {
    case HPM_FORCE_WAIT_DETACH:
        return !b->conn || !before(now_ms, s->phase_ms) ? HPM_ROLE_SCFG_SINK : HPM_ROLE_NONE;
    case HPM_FORCE_WAIT_ATTACH:
        if (!good) {
            s->good_seen = false;
        } else if (!s->good_seen) {
            s->good_seen = true;
            s->good_since_ms = now_ms;
        } else if (!before(now_ms, s->good_since_ms + HPM_ROLE_GOOD_MS)) {
            return HPM_ROLE_SCFG_RESTORE;
        }
        return before(now_ms, s->phase_ms) ? HPM_ROLE_NONE : HPM_ROLE_SCFG_RESTORE;
    default:
        return before(now_ms, s->next_ms) ? HPM_ROLE_NONE : HPM_ROLE_SCFG_RESTORE;
    }
}

enum hpm_role_act hpm_role_step(struct hpm_role *s, const struct hpm_port *p, u32 now_ms)
{
    struct hpm_role_bits b;
    enum hpm_role_partner pt;
    enum hpm_role_act want;

    hpm_role_bits(p, &b);
    if (s->phase != HPM_FORCE_IDLE) {
        if (!b.plug || !b.conn) {
            forget_partner(s);
            s->in_attach = false;
        }
        return force_step(s, &b, now_ms);
    }
    if (!b.plug || !b.conn) {
        if (!b.plug || s->in_attach) /* the attach ended: its partner is forgotten. What arrives while the port is CC-only belongs to the next one. */
            forget_partner(s);
        s->in_attach = false;
        return HPM_ROLE_NONE;
    }
    if (!s->in_attach) {
        s->in_attach = true;
        s->attach_ms = now_ms;
        s->tries = 0;
        s->id_reads = 0;
        s->gave_up = s->fixed_logged = s->line_done = s->stop_swuf = s->stop_swsk = s->swuf_second = false;
        s->attaches++;
        if (!s->cmds || before(s->next_ms, now_ms + HPM_ROLE_SETTLE_MS)) /* a gap that an earlier attach's command left stands when it is the later time */
            s->next_ms = now_ms + HPM_ROLE_SETTLE_MS;
    }
    if (!b.consistent || (!b.dfp && !b.source))
        return HPM_ROLE_NONE;
    pt = hpm_role_partner(s);
    if (pt != HPM_PARTNER_APPLE_HOST && pt != HPM_PARTNER_APPLE_VDM)
        return HPM_ROLE_NONE;
    if (before(now_ms, s->next_ms))
        return HPM_ROLE_NONE;
    want = b.dfp ? HPM_ROLE_SWUF : HPM_ROLE_SWSK; /* the data role first: it is what the debug link needs */
    if (want == HPM_ROLE_SWUF && op_closed(s, want) && b.source && !op_closed(s, HPM_ROLE_SWSK))
        want = HPM_ROLE_SWSK; /* step a: SWUF is closed and the M5 is the source: the power role first, then SWUF once more (hpm_role_done) */
    if (s->tries >= HPM_ROLE_TRIES || s->cmds >= HPM_ROLE_BOOT_MAX || op_closed(s, want)) {
        if (s->gave_up)
            return HPM_ROLE_NONE;
        if (b.dfp && !s->hold_over && !s->no_force && s->have_cfg && s->cfg_ok && s->forced < HPM_ROLE_FORCE_MAX)
            return HPM_ROLE_SCFG_OFF; /* step b */
        s->gave_up = true;
        return s->tries || s->forced ? HPM_ROLE_GAVE_UP : HPM_ROLE_NONE; /* nothing was sent in this attach: the attach line said why */
    }
    return want;
}

const char *hpm_role_op(enum hpm_role_act a)
{
    switch (a) {
    case HPM_ROLE_SWUF:
        return "SWUF";
    case HPM_ROLE_SWSK:
        return "SWSk";
    case HPM_ROLE_SCFG_OFF:
    case HPM_ROLE_SCFG_SINK:
    case HPM_ROLE_SCFG_RESTORE:
        return "SCfg";
    default:
        return NULL;
    }
}

static bool is_scfg(enum hpm_role_act a)
{
    return a == HPM_ROLE_SCFG_OFF || a == HPM_ROLE_SCFG_SINK || a == HPM_ROLE_SCFG_RESTORE;
}

const char *hpm_role_step_name(enum hpm_role_act a)
{
    return is_scfg(a) ? "b" : "a";
}

const char *hpm_role_label(enum hpm_role_act a)
{
    switch (a) {
    case HPM_ROLE_SCFG_OFF:
        return "SCfg off";
    case HPM_ROLE_SCFG_SINK:
        return "SCfg sink-only";
    case HPM_ROLE_SCFG_RESTORE:
        return "SCfg restore";
    default:
        return hpm_role_op(a) ? hpm_role_op(a) : "?";
    }
}

/* An SCfg ended (begin failed: rc != HPM_OK and nothing is pending). clean = the chip said no before doing anything. */
static void scfg_done(struct hpm_role *s, enum hpm_role_act a, int rc, u8 result, u32 now_ms)
{
    bool ok = rc == HPM_OK && result == 0;
    bool clean = rc == HPM_E_REJECTED || (rc == HPM_OK && result != 0);

    s->scfg_cmds++;
    if (a == HPM_ROLE_SCFG_OFF) {
        if (ok) {
            s->cfg_dirty = true;
            s->phase = HPM_FORCE_WAIT_DETACH;
            s->phase_ms = now_ms + HPM_ROLE_DETACH_MS;
        } else if (clean) {
            s->no_force = true; /* the controller does not take SCfg here: step b is over for the boot, nothing was changed */
        } else {
            s->cfg_dirty = true; /* no answer: it may have been applied */
            s->phase = HPM_FORCE_NEED_RESTORE;
            s->next_ms = now_ms;
        }
    } else if (a == HPM_ROLE_SCFG_SINK) {
        if (ok) {
            s->phase = HPM_FORCE_WAIT_ATTACH;
            s->phase_ms = now_ms + HPM_ROLE_REATTACH_MS;
            s->good_seen = false;
        } else {
            s->phase = HPM_FORCE_NEED_RESTORE; /* the port is still disabled: the original words go back at once */
            s->next_ms = now_ms;
        }
    } else if (ok) {
        s->cfg_dirty = false;
        s->phase = HPM_FORCE_IDLE;
        s->restore_tries = 0;
        s->forced++;
        s->next_ms = now_ms + HPM_ROLE_SETTLE_MS;
    } else if (++s->restore_tries >= HPM_ROLE_RESTORE_TRIES) {
        s->phase = HPM_FORCE_IDLE;
        s->restore_fail++;
        s->no_force = true;
        s->forced++;
    } else {
        s->phase = HPM_FORCE_NEED_RESTORE;
        s->next_ms = now_ms + 500;
    }
}

const char *hpm_role_result_name(u8 r)
{
    switch (r & 0x0f) {
    case 0:
        return "ok";
    case 1:
        return "wait/timeout";
    case 3:
        return "rejected";
    case 4:
        return "rx-locked";
    default:
        return "?";
    }
}

const char *hpm_role_text(const struct hpm_port *p)
{
    struct hpm_role_bits b;

    hpm_role_bits(p, &b);
    if (!b.consistent)
        return "role bits disagree";
    if (b.dfp && b.source)
        return "M5 is DFP+source";
    if (b.dfp)
        return "M5 is DFP+sink";
    if (b.source)
        return "M5 is UFP+source";
    return "M5 is UFP+sink";
}

int hpm_role_fmt_partner(char *buf, size_t n, const struct hpm_role *s)
{
    switch (hpm_role_partner(s)) {
    case HPM_PARTNER_APPLE_HOST:
        return snprintf(buf, n, "Apple host (id 0x%08x pid 0x%04x)", s->id_header, s->pid);
    case HPM_PARTNER_OTHER:
        return snprintf(buf, n, "not an Apple host (id 0x%08x pid 0x%04x)", s->id_header, s->pid);
    case HPM_PARTNER_APPLE_VDM:
        return snprintf(buf, n, "Apple (VDM 0x%08x; 0x48 reads=%u rc=%d n=%u)", s->vdm_w0, s->id_reads, s->id_rc, s->id_n);
    default:
        return snprintf(buf, n, "not identified (0x48 reads=%u rc=%d n=%u, no Apple VDM)", s->id_reads, s->id_rc, s->id_n);
    }
}

bool hpm_role_attach_line(struct hpm_role *s, const struct hpm_port *p, u32 now_ms, char *buf, size_t n, bool *act)
{
    struct hpm_role_bits b;
    enum hpm_role_partner pt = hpm_role_partner(s);
    enum hpm_role_act want;
    char port[96], partner[96];
    const char *why;

    *act = false;
    hpm_role_bits(p, &b);
    if (!s->in_attach || s->line_done || !b.plug || !b.conn || before(now_ms, s->attach_ms + HPM_ROLE_SETTLE_MS))
        return false;
    hpm_fmt_port(port, sizeof port, p, false);
    if (!b.consistent || (!b.dfp && !b.source)) {
        s->line_done = true;
        snprintf(buf, n, "hpm: role: attach #%u: %s: %s (%s)", s->attaches, hpm_role_text(p),
                 b.consistent ? "roles are right for the debug link, nothing to do" : "nothing sent", port);
        return true;
    }
    if (pt == HPM_PARTNER_UNKNOWN && before(now_ms, s->attach_ms + HPM_ROLE_ID_WAIT_MS))
        return false; /* still reading 0x48 */
    s->line_done = true;
    want = b.dfp ? HPM_ROLE_SWUF : HPM_ROLE_SWSK;
    if (want == HPM_ROLE_SWUF && op_closed(s, want) && b.source && !op_closed(s, HPM_ROLE_SWSK))
        want = HPM_ROLE_SWSK;
    if (pt == HPM_PARTNER_UNKNOWN || pt == HPM_PARTNER_OTHER) {
        why = "nothing sent";
    } else if (s->cmds < HPM_ROLE_BOOT_MAX && !op_closed(s, want)) {
        *act = true;
        why = want == HPM_ROLE_SWUF ? "will send SWUF" : "will send SWSk";
    } else if (b.dfp && !s->hold_over && !s->no_force && s->have_cfg && s->cfg_ok && s->forced < HPM_ROLE_FORCE_MAX) {
        *act = true;
        why = "swaps are closed, will re-attach sink-only (step b)";
    } else {
        why = s->cmds >= HPM_ROLE_BOOT_MAX ? "nothing sent, the boot's swaps are used up" : "nothing sent, the swaps got !CMD and step b is off or used up";
    }
    hpm_role_fmt_partner(partner, sizeof partner, s);
    snprintf(buf, n, "hpm: role: attach #%u: %s, partner %s: %s (%s)", s->attaches, hpm_role_text(p), partner, why, port);
    return true;
}

void hpm_role_issued(struct hpm_role *s, enum hpm_role_act a, int rc, u32 now_ms)
{
    if (rc == HPM_OK) {
        s->pending = a;
        s->pending_ms = now_ms;
        return;
    }
    if (is_scfg(a)) {
        scfg_done(s, a, rc == HPM_E_REJECTED ? HPM_E_IO : rc, 0xff, now_ms); /* not written, or unknown: never "clean" for a restore's sake */
        return;
    }
    s->tries++;
    s->cmds++;
    s->failed++;
    s->next_ms = now_ms + HPM_ROLE_GAP_MS;
}

bool hpm_role_cmd_expired(const struct hpm_role *s, u32 now_ms)
{
    return s->pending != HPM_ROLE_NONE && !before(now_ms, s->pending_ms + HPM_ROLE_CMD_MS);
}

enum hpm_role_act hpm_role_done(struct hpm_role *s, int rc, u8 result, u32 now_ms)
{
    enum hpm_role_act a = s->pending;
    bool swuf = a == HPM_ROLE_SWUF;

    s->pending = HPM_ROLE_NONE;
    if (is_scfg(a)) {
        scfg_done(s, a, rc, result, now_ms);
        return a;
    }
    s->tries++;
    s->cmds++;
    s->next_ms = now_ms + HPM_ROLE_NEXT_MS;
    if (rc == HPM_OK && result == 0) {
        if (swuf) {
            s->swuf_ok++;
        } else {
            s->swsk_ok++;
            if (!s->swuf_second) { /* step a: the M5 is the sink now, the data swap gets one more try */
                s->swuf_second = true;
                s->stop_swuf = false;
            }
        }
    } else if (rc == HPM_OK && result == 1) {
        s->waited++; /* roleSwap returns 0xe00002d8 for it and the timer callback tries again */
    } else if (rc == HPM_OK) {
        s->refused++;
        if (swuf)
            s->stop_swuf = true;
        else
            s->stop_swsk = true;
    } else if (rc == HPM_E_REJECTED) {
        s->unknown_cmd++;
        if (swuf)
            s->no_swuf = true;
        else
            s->no_swsk = true;
    } else {
        s->failed++;
        s->next_ms = now_ms + HPM_ROLE_GAP_MS;
    }
    return a;
}

bool hpm_role_fixed_now(struct hpm_role *s, const struct hpm_port *p)
{
    struct hpm_role_bits b;

    hpm_role_bits(p, &b);
    if (!s->in_attach || !s->tries || s->fixed_logged || !b.plug || !b.conn || !b.consistent || b.dfp || b.source)
        return false;
    s->fixed_logged = true;
    s->fixed++;
    return true;
}

int hpm_role_fmt(char *buf, size_t n, int kind, enum hpm_role_act a, const struct hpm_role *s, const struct hpm_port *p, int rc, u8 result, u32 ms, u32 claim)
{
    char port[96], partner[96];
    const char *op = hpm_role_label(a), *st = hpm_role_step_name(a), *next;

    hpm_fmt_port(port, sizeof port, p, false);
    hpm_role_fmt_partner(partner, sizeof partner, s);
    switch (kind) {
    case 0:
        if (is_scfg(a))
            return snprintf(buf, n, "hpm: role: step b: %s sent, forced re-attach %u of %u (%s; %s)", op, s->forced + 1, HPM_ROLE_FORCE_MAX, hpm_role_text(p), port);
        return snprintf(buf, n, "hpm: role: step a: %s #%u sent (%s, partner %s; %s)", op, s->tries + 1, hpm_role_text(p), partner, port);
    case 1:
        if (is_scfg(a)) {
            if (rc == HPM_OK && result == 0)
                next = a == HPM_ROLE_SCFG_OFF ? "port disabled, waiting for the detach" :
                       a == HPM_ROLE_SCFG_SINK ? "port is sink-only, waiting for the M1 to attach as source" : "original port configuration is back";
            else if (s->phase == HPM_FORCE_NEED_RESTORE)
                next = "failed, the original configuration is sent next";
            else if (a == HPM_ROLE_SCFG_RESTORE)
                next = "RESTORE FAILED, the port configuration may be left changed";
            else
                next = "not taken, nothing changed, step b is off for this boot";
            return snprintf(buf, n, "hpm: role: step b: %s rc=%d %s result=0x%02x after %u ms claim=0x%08x: %s", op, rc, hpm_rc_name(rc), result, ms, claim, next);
        }
        if (rc == HPM_OK && result == 0)
            next = "accepted, waiting for the role to change";
        else if (rc == HPM_OK && result == 1)
            next = "the swap has to wait, next try in 1000 ms";
        else if (rc == HPM_OK)
            next = "refused, not sent again in this attach";
        else if (rc == HPM_E_REJECTED)
            next = "the controller does not take this command (!CMD), not sent again in this boot";
        else if (rc == HPM_E_TIMEOUT)
            next = "no answer by the deadline, ABRT sent";
        else
            next = "not carried out";
        return snprintf(buf, n, "hpm: role: step %s: %s #%u rc=%d %s result=0x%02x %s after %u ms claim=0x%08x: %s", st, op, s->tries, rc, hpm_rc_name(rc), result,
                        rc == HPM_OK ? hpm_role_result_name(result) : "-", ms, claim, next);
    case 2:
        return snprintf(buf, n, "hpm: role: %s, partner %s: gave up after %u swaps in this attach (%u in the boot) and %u forced re-attaches, port left as it is (%s)",
                        hpm_role_text(p), partner, s->tries, s->cmds, s->forced, port);
    default:
        return snprintf(buf, n, "hpm: role: fixed, %s after %u commands in this attach (%s)", hpm_role_text(p), s->tries, port);
    }
}
