/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pure half of the hpm0 debug-mux arming: the 4CC mailbox, the arming sequence, the port decode, the watch and the console text (hpm_arm_core.h). */

#include "hpm_arm_core.h"
#include "dbg/native_kis_core.h"
#include <stdio.h>
#include <string.h>

bool hpm_write_allowed(u8 reg)
{
    return reg == HPM_REG_CMD || reg == HPM_REG_DATA;
}

const char *hpm_rc_name(int rc)
{
    switch (rc) {
    case HPM_OK:
        return "ok";
    case HPM_E_IO:
        return "io";
    case HPM_E_BUSY:
        return "busy";
    case HPM_E_PAYLOAD:
        return "payload";
    case HPM_E_WRITE:
        return "write";
    case HPM_E_POLICY:
        return "policy";
    case HPM_E_REJECTED:
        return "rejected";
    case HPM_E_TIMEOUT:
        return "timeout";
    case HPM_E_PENDING:
        return "pending";
    default:
        return "?";
    }
}

static int io_write(const struct hpm_io *io, u8 reg, const u8 *buf, size_t len)
{
    if (!hpm_write_allowed(reg))
        return HPM_E_POLICY;
    return io->write(io->ctx, reg, buf, len) ? -1 : 0;
}

static int read_claim(const struct hpm_io *io, u32 *claim)
{
    u8 b[4];

    if (io->read(io->ctx, HPM_REG_CMD, b, sizeof b))
        return HPM_E_IO;
    *claim = (u32)b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24;
    return 0;
}

static const u8 abrt[4] = {'A', 'B', 'R', 'T'};

int hpm_cc_begin(const struct hpm_io *io, const char op[4], const u8 *data, u8 len, u32 *claim)
{
    int rc;

    *claim = 0;
    if ((rc = read_claim(io, claim)))
        return rc;
    if (*claim != 0 && *claim != HPM_CLAIM_REJECT) { /* another owner: abort its command, as the kext does */
        u32 i;

        if (io_write(io, HPM_REG_CMD, abrt, sizeof abrt))
            return HPM_E_WRITE;
        for (i = 0; i < HPM_POLLS; i++) {
            if ((rc = read_claim(io, claim)))
                return rc;
            if (*claim == 0 || *claim == HPM_CLAIM_REJECT)
                break;
            io->pause(io->ctx);
        }
        if (*claim != 0 && *claim != HPM_CLAIM_REJECT)
            return HPM_E_BUSY;
    }
    if (len && io_write(io, HPM_REG_DATA, data, len))
        return HPM_E_PAYLOAD;
    if (io_write(io, HPM_REG_CMD, (const u8 *)op, 4))
        return HPM_E_WRITE;
    return HPM_OK;
}

int hpm_cc_check(const struct hpm_io *io, u32 *claim)
{
    static const u8 zero[4];
    int rc;

    if ((rc = read_claim(io, claim)))
        return rc;
    if (*claim == 0)
        return HPM_OK;
    if (*claim != HPM_CLAIM_REJECT)
        return HPM_E_PENDING;
    io_write(io, HPM_REG_CMD, zero, sizeof zero); /* atomic4CC clears a "!CMD" before it returns 0xe00002e6 */
    return HPM_E_REJECTED;
}

int hpm_cc_abort(const struct hpm_io *io, u32 *claim)
{
    static const u8 zero[4];
    const u32 abrt_word = (u32)'A' | (u32)'B' << 8 | (u32)'R' << 16 | (u32)'T' << 24;
    int rc;

    if (io_write(io, HPM_REG_CMD, abrt, sizeof abrt))
        return HPM_E_WRITE;
    for (u32 i = 0; i < HPM_POLLS; i++) {
        if ((rc = read_claim(io, claim)))
            return rc;
        if (*claim != abrt_word)
            return HPM_OK;
        io->pause(io->ctx);
    }
    return io_write(io, HPM_REG_CMD, zero, sizeof zero) ? HPM_E_WRITE : HPM_OK; /* the chip left the "ABRT": atomic4CC writes 0 over it */
}

int hpm_cc_exec(const struct hpm_io *io, const char op[4], const u8 *data, u8 len, u32 *claim)
{
    int rc;

    if ((rc = hpm_cc_begin(io, op, data, len, claim)))
        return rc;
    for (u32 i = 0; i < HPM_POLLS; i++) {
        if ((rc = read_claim(io, claim)))
            return rc;
        if (*claim == 0)
            return HPM_OK;
        if (*claim == HPM_CLAIM_REJECT)
            return HPM_E_REJECTED;
        io->pause(io->ctx);
    }
    return HPM_E_TIMEOUT;
}

static const struct hpm_step seq[] = {
    {"UFPf", {'U', 'F', 'P', 'f'}, {0x81}, 1},
    {"KDP", {'K', 'D', 'P', ' '}, {0}, 0},
};

const struct hpm_step *hpm_arm_steps(size_t *n)
{
    *n = sizeof seq / sizeof seq[0];
    return seq;
}

int hpm_arm_run(const struct hpm_io *io, struct hpm_arm_result *r)
{
    size_t n;
    const struct hpm_step *s = hpm_arm_steps(&n);

    memset(r, 0, sizeof *r);
    for (size_t i = 0; i < n && i < HPM_MAX_STEPS; i++) {
        int rc = hpm_cc_exec(io, s[i].op, s[i].data, s[i].len, &r->claim);

        r->step_rc[i] = rc;
        r->steps_run = (u32)i + 1;
        if (!rc) {
            r->steps_ok++;
            continue;
        }
        if (!r->rc) {
            r->rc = rc;
            r->cmd = s[i].name;
        }
        if (rc != HPM_E_REJECTED) /* a bus or mailbox fault: the next command would run on a mailbox that cannot be trusted */
            break;
    }
    return r->rc;
}

int hpm_sample(const struct hpm_io *io, struct hpm_port *p, u8 *bad)
{
    memset(p, 0, sizeof *p);
    if (io->read(io->ctx, HPM_REG_STATUS, p->status, sizeof p->status)) {
        *bad = HPM_REG_STATUS;
        return HPM_E_IO;
    }
    if (io->read(io->ctx, HPM_REG_DATA_STATUS, p->data, sizeof p->data)) {
        *bad = HPM_REG_DATA_STATUS;
        return HPM_E_IO;
    }
    if (io->read(io->ctx, HPM_REG_MODE, p->mode, sizeof p->mode)) {
        *bad = HPM_REG_MODE;
        return HPM_E_IO;
    }
    return 0;
}

static u32 le32(const u8 *b)
{
    return (u32)b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24;
}

void hpm_decode(const struct hpm_port *p, struct hpm_fields *f)
{
    u32 d = le32(p->data);

    f->plug = p->status[0] & 1;
    f->usb2 = d & (1u << 4 | 1u << 5);
    f->usb3 = d & (1u << 5);
    f->ufp = d & (1u << 7);
    f->dp = d & (1u << 8);
    f->tbt = d & (1u << 16 | 1u << 23);
}

bool hpm_port_cc_only(const struct hpm_port *p)
{
    struct hpm_fields f;

    hpm_decode(p, &f);
    return f.plug && !f.usb2;
}

bool hpm_port_equal(const struct hpm_port *a, const struct hpm_port *b)
{
    return !memcmp(a->status, b->status, sizeof a->status) && !memcmp(a->data, b->data, sizeof a->data) && !memcmp(a->mode, b->mode, sizeof a->mode);
}

void hpm_watch_armed(struct hpm_watch *w, u32 now_ms)
{
    w->have_arm = true;
    w->last_arm_ms = now_ms;
}

u32 hpm_watch_cc_ms(const struct hpm_watch *w, u32 now_ms)
{
    return w->in_cc ? now_ms - w->cc_since_ms : 0;
}

enum hpm_act hpm_watch_step(struct hpm_watch *w, const struct hpm_port *cur, u32 now_ms, struct hpm_port *prev)
{
    bool changed = false, cc = hpm_port_cc_only(cur);

    if (!w->have) {
        w->have = true;
        w->last = *cur;
    } else if (!hpm_port_equal(&w->last, cur)) {
        changed = true;
        w->changes++;
    }
    *prev = w->last;
    w->last = *cur;

    if (!cc) {
        w->in_cc = false;
    } else if (!w->in_cc) {
        w->in_cc = true;
        w->cc_since_ms = now_ms;
        w->rearmed_this_episode = false;
    }
    if (w->in_cc && !w->rearmed_this_episode && now_ms - w->cc_since_ms >= HPM_CC_SETTLE_MS && w->rearms < HPM_REARM_MAX &&
        (!w->have_arm || now_ms - w->last_arm_ms >= HPM_REARM_MIN_GAP_MS)) {
        w->rearmed_this_episode = true;
        w->rearms++;
        w->have_arm = true;
        w->last_arm_ms = now_ms;
        return HPM_ACT_REARM;
    }
    return changed ? HPM_ACT_CHANGED : HPM_ACT_NONE;
}

u32 hpm_poll_next(u32 now_ms, u32 fails)
{
    return now_ms + (fails >= HPM_POLL_FAILS ? HPM_POLL_BACKOFF_MS : HPM_POLL_MS);
}

bool hpm_poll_due(u32 now_ms, u32 next_ms)
{
    return (s32)(now_ms - next_ms) >= 0;
}

static int hex(char *buf, size_t n, const u8 *b, size_t len)
{
    int w = 0;

    for (size_t i = 0; i < len; i++) {
        int k = snprintf(buf + w, w < (int)n ? n - w : 0, "%02x", b[i]);

        if (k < 0)
            return k;
        w += k;
    }
    return w;
}

/* the mode word as text: unprintable bytes are dots, trailing spaces and NULs are dropped */
static void mode_text(const u8 *m, char *out)
{
    size_t len = 4;

    for (size_t i = 0; i < 4; i++)
        out[i] = m[i] >= 0x20 && m[i] < 0x7f ? (char)m[i] : '.';
    while (len && (m[len - 1] == ' ' || m[len - 1] == 0))
        len--;
    out[len] = 0;
}

int hpm_fmt_flags(char *buf, size_t n, const struct hpm_port *p)
{
    struct hpm_fields f;

    hpm_decode(p, &f);
    return snprintf(buf, n, "plug=%d usb2=%d usb3=%d dp=%d tbt=%d ufp=%d", f.plug, f.usb2, f.usb3, f.dp, f.tbt, f.ufp);
}

int hpm_fmt_port(char *buf, size_t n, const struct hpm_port *p, bool decode)
{
    char mode[5], st[11], da[11], flags[48];

    hex(st, sizeof st, p->status, 5);
    hex(da, sizeof da, p->data, 5);
    mode_text(p->mode, mode);
    if (!decode)
        return snprintf(buf, n, "status=%s data=%s mode=%s", st, da, mode);
    hpm_fmt_flags(flags, sizeof flags, p);
    return snprintf(buf, n, "status=%s data=%s mode=%s %s", st, da, mode, flags);
}

/* the failures after the first one: `; KDP rc -100 rejected` */
static int more_failures(char *buf, size_t n, const struct hpm_arm_result *r)
{
    size_t nsteps;
    const struct hpm_step *s = hpm_arm_steps(&nsteps);
    int w = 0;

    buf[0] = 0;
    for (size_t i = 0; i < nsteps && i < r->steps_run && i < HPM_MAX_STEPS; i++) {
        if (!r->step_rc[i] || (r->cmd && !strcmp(s[i].name, r->cmd)))
            continue;
        w += snprintf(buf + w, n - w, "; %s rc %d %s", s[i].name, r->step_rc[i], hpm_rc_name(r->step_rc[i]));
    }
    return w;
}

int hpm_fmt_arm(char *buf, size_t n, const struct hpm_arm_result *r, const struct hpm_port *p)
{
    char mode[5], st[11], da[11], more[64];

    if (p) {
        hex(st, sizeof st, p->status, 5);
        hex(da, sizeof da, p->data, 5);
        mode_text(p->mode, mode);
    }
    if (!r->rc) {
        if (!p)
            return snprintf(buf, n, "hpm: debug mux armed (port unreadable afterwards)");
        return snprintf(buf, n, "hpm: debug mux armed (mode=%s status=%s data_status=%s)", mode, st, da);
    }
    more_failures(more, sizeof more, r);
    if (!p)
        return snprintf(buf, n, "hpm: debug mux arm FAILED (%s rc %d %s%s; port unreadable)", r->cmd ? r->cmd : "?", r->rc, hpm_rc_name(r->rc), more);
    return snprintf(buf, n, "hpm: debug mux arm FAILED (%s rc %d %s%s; mode=%s status=%s data_status=%s)", r->cmd ? r->cmd : "?", r->rc, hpm_rc_name(r->rc), more, mode, st,
                    da);
}

int hpm_fmt_diff(char *buf, size_t n, const struct hpm_port *a, const struct hpm_port *b)
{
    size_t w = 0;
    char x[11], y[11];

    buf[0] = 0;
    if (memcmp(a->status, b->status, 5)) {
        hex(x, sizeof x, a->status, 5);
        hex(y, sizeof y, b->status, 5);
        w += snprintf(buf + w, n - w, "%sstatus %s->%s", w ? " " : "", x, y);
    }
    if (memcmp(a->data, b->data, 5)) {
        hex(x, sizeof x, a->data, 5);
        hex(y, sizeof y, b->data, 5);
        w += snprintf(buf + w, n - w, "%sdata %s->%s", w ? " " : "", x, y);
    }
    if (memcmp(a->mode, b->mode, 4)) {
        char ma[5], mb[5];

        mode_text(a->mode, ma);
        mode_text(b->mode, mb);
        w += snprintf(buf + w, n - w, "%smode %s->%s", w ? " " : "", ma, mb);
    }
    if (!w)
        w = snprintf(buf, n, "same");
    return (int)w;
}

/* no plug, CC-only, USB2 or USB3 (the class that decides whether the debug link can come up); the +DP/+TBT suffix is added by the caller */
static const char *port_class(const struct hpm_fields *f)
{
    if (!f->plug)
        return "no plug";
    if (!f->usb2)
        return "CC-only";
    return f->usb3 ? "USB3" : "USB2";
}

int hpm_fmt_event(char *buf, size_t n, const struct hpm_port *prev, const struct hpm_port *cur)
{
    struct hpm_fields p, c;
    char port[96], why[24], ma[5], mb[5];

    hpm_decode(prev, &p);
    hpm_decode(cur, &c);
    if (p.plug != c.plug)
        snprintf(why, sizeof why, "%s", c.plug ? "plug in" : "unplug");
    else if (strcmp(port_class(&p), port_class(&c)))
        snprintf(why, sizeof why, "was %s", port_class(&p));
    else if (memcmp(prev->mode, cur->mode, 4)) {
        mode_text(prev->mode, ma);
        mode_text(cur->mode, mb);
        snprintf(why, sizeof why, "mode %s->%s", ma, mb);
    } else
        snprintf(why, sizeof why, "status bits changed");
    hpm_fmt_port(port, sizeof port, cur, false);
    return snprintf(buf, n, "%s%s%s, %s (%s)", port_class(&c), c.dp ? "+DP" : "", c.tbt ? "+TBT" : "", why, port);
}

int hpm_event_level(const struct hpm_port *prev, const struct hpm_port *cur)
{
    struct hpm_fields p, c;

    hpm_decode(prev, &p);
    hpm_decode(cur, &c);
    return c.plug && !c.usb2 && p.plug ? 2 : 1;
}

int hpm_fmt_hex(char *buf, size_t n, const u8 *b, size_t len)
{
    return hex(buf, n, b, len);
}

int hpm_fmt_vdm_rx(char *buf, size_t n, const u8 *raw, size_t len)
{
    int w;
    size_t avail;

    if (!len)
        return snprintf(buf, n, "seq=? sop=? n=?");
    w = snprintf(buf, n, "seq=%u sop=%u n=%u", raw[0] >> 5, (raw[0] >> 3) & 3, raw[0] & 7);
    avail = (len - 1) / 4;
    if (avail > 7)
        avail = 7;
    for (size_t i = 0; i < avail && w >= 0 && (size_t)w < n; i++) {
        const u8 *q = raw + 1 + 4 * i;
        u32 v = q[0] | (u32)q[1] << 8 | (u32)q[2] << 16 | (u32)q[3] << 24;

        w += snprintf(buf + w, n - w, " w%u=0x%08x", (u32)i, v);
    }
    return w;
}

enum hpm_vdm_ev hpm_vdm_step(struct hpm_vdm_watch *w, const u8 *raw, size_t len)
{
    bool same;

    if (len > HPM_VDM_MAX)
        len = HPM_VDM_MAX;
    if (!w->have) {
        memcpy(w->last, raw, len);
        w->len = (u8)len;
        w->have = true;
        return HPM_VDM_BASELINE;
    }
    same = w->len == len && !memcmp(w->last, raw, len);
    if (same)
        return HPM_VDM_NONE;
    memcpy(w->last, raw, len);
    w->len = (u8)len;
    w->changes++;
    return HPM_VDM_CHANGED;
}

const char *hpm_vdm_tag(const u8 *raw, size_t len)
{
    u32 w0, w1;

    if (len < 9)
        return NULL;
    w0 = le32(raw + 1);
    w1 = le32(raw + 5);
    if ((w1 & 0xffffu) == 0x4606u && (w1 & (1u << 25)))
        return "debugusb-exit";
    switch (w1) {
    case 0x01824606u:
        return w0 == 0x05AC8012u ? "debugusb" : NULL;
    case 0x01840306u:
        return "serial";
    case 0x00000105u:
        return "reboot";
    case 0x00000106u:
        return "dfu";
    default:
        return NULL;
    }
}

bool hpm_vdm_tag_is_debugusb(const char *tag)
{
    return tag && !strcmp(tag, "debugusb");
}

bool hpm_debugusb_record(const u8 *status, size_t slen, const u8 *mbox, size_t mlen)
{
    if (!status || !mbox || slen < 1 || !(status[0] & 1))
        return false;
    return hpm_vdm_tag_is_debugusb(hpm_vdm_tag(mbox, mlen));
}

int hpm_vdm_native_event(enum hpm_vdm_ev ev, const char *tag)
{
    if (!hpm_vdm_tag_is_debugusb(tag))
        return -1;
    return ev == HPM_VDM_CHANGED ? NEV_RECORD : ev == HPM_VDM_BASELINE ? NEV_BOOT_RECORD : -1;
}

int hpm_fmt_vdm_event(char *buf, size_t n, u8 reg, const u8 *raw, size_t len, bool baseline)
{
    const char *tag = hpm_vdm_tag(raw, len);
    int w = snprintf(buf, n, "vdm rx%s%s ", reg == HPM_REG_VDM_MBOX ? "(0x4d)" : "", baseline ? " at boot" : "");

    if (w >= 0 && (size_t)w < n)
        w += hpm_fmt_vdm_rx(buf + w, n - w, raw, len);
    if (tag && w >= 0 && (size_t)w < n)
        w += snprintf(buf + w, n - w, " (%s)", tag);
    if (reg == HPM_REG_VDM_MBOX && w >= 0 && (size_t)w < n) {
        w += snprintf(buf + w, n - w, " raw=");
        if (w >= 0 && (size_t)w < n)
            w += hpm_fmt_hex(buf + w, n - w, raw, len);
    }
    return w;
}

bool hpm_tick_watch_step(struct hpm_tick_watch *t, const u8 *raw, size_t len)
{
    enum hpm_vdm_ev ev = hpm_vdm_step(&t->w, raw, len);

    t->reads++;
    if (!t->latched && hpm_vdm_native_event(ev, hpm_vdm_tag(raw, len)) >= 0)
        t->latched = true;
    return t->latched;
}

int hpm_fmt_trace(char *buf, size_t n, const struct hpm_trace *t)
{
    int w = snprintf(buf, n, "hpm: trace #%u +%ums", t->n, t->t_ms);

    if (w < 0 || (size_t)w >= n)
        return w;
    if (t->pwr_ok)
        w += snprintf(buf + w, n - w, " pwr=0x%02x", t->pwr);
    else
        w += snprintf(buf + w, n - w, " pwr=?");
    if (w < 0 || (size_t)w >= n)
        return w;
    w += snprintf(buf + w, n - w, " int=");
    if (t->int_ok && (size_t)w < n)
        w += hpm_fmt_hex(buf + w, n - w, t->intev, HPM_INT_EVENT_LEN);
    else if ((size_t)w < n)
        w += snprintf(buf + w, n - w, "?");
    if (w < 0 || (size_t)w >= n)
        return w;
    w += snprintf(buf + w, n - w, " ");
    if (t->port_ok && (size_t)w < n)
        w += hpm_fmt_port(buf + w, n - w, &t->port, true);
    else if ((size_t)w < n)
        w += snprintf(buf + w, n - w, "port=unreadable(reg 0x%02x)", t->bad_reg);
    if (w < 0 || (size_t)w >= n)
        return w;
    if (t->crumb_ok)
        w += snprintf(buf + w, n - w, " | pmu boot_stage=0x%02x error_count=%u error_stage=0x%02x", t->boot_stage, t->error_count, t->error_stage);
    else
        w += snprintf(buf + w, n - w, " | pmu crumb=unread");
    return w;
}

u32 hpm_trace_due(u32 count, u32 now_ms, u32 next_ms)
{
    if (count >= HPM_TRACE_MAX)
        return 0;
    if (next_ms && (s32)(now_ms - next_ms) < 0)
        return 0;
    return count + 1;
}
