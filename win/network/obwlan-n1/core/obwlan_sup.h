/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obwlan: how the driver keeps from being left without a network. Pure C, no clock of its own (every time is given, in ms since the boot), host-tested
 * (tests/obwlan_host/test_sup.c). Four parts:
 *   join plan    one connect task of Windows: which candidate is joined after a refusal, and when (obw_jp_*)
 *   link watch   a link the firmware still calls up and that carries nothing any more (obw_lw_*)
 *   ladder       no link and nobody working on one: ask Windows again, restart the firmware's interface, restart the device (obw_sup_*), pauses that grow
 *   ring         one line per event that matters, kept in the registry over reboots: numbers only, no name, no address, no key (obw_ring_*)
 * Nothing here waits: a wait is a time the glue compares with the clock when an event or its one-shot timer runs. */
#ifndef OBWLAN_SUP_H
#define OBWLAN_SUP_H
#include "obwlan_core.h"

/* a short tag of a name or an address (FNV-1a): tells two apart, does not give one back. Start with OBW_TAG0 */
#define OBW_TAG0 2166136261u
OBW_INLINE u32 obw_tag(u32 h, const u8 *p, u32 n)
{
    while (n--)
        h = (h ^ *p++) * 16777619u;
    return h;
}

/* of a network's name; never 0 */
OBW_INLINE u32 obw_net_tag(const u8 *ssid, u32 len)
{
    u32 h = obw_tag(OBW_TAG0, ssid, len);

    return h ? h : 1u;
}

/* first, then twice as much each time, at most `cap`. n = pauses already made */
OBW_INLINE u64 obw_pause(u64 first, u32 n, u64 cap)
{
    while (n-- && first < cap)
        first *= 2;
    return first < cap ? first : cap;
}

/* ---- the join plan ----
 * Times in the saved logs (66 joins): a link is up 85..426 ms after AciConnect, a refusal comes after 46..1907 ms. Windows gives a connect task 30 s and two
 * tasks with a scan between them 60 s (WifiCx's task timer, wlanmsm's association timer), then it takes the adapter down: the last join starts early enough. */
#define OBW_JP_START_MS 15000u /* no join starts later than this after the task's start */
#define OBW_JP_JOIN_MS 8000u   /* one join, from AciConnect to its answer */
#define OBW_JP_TASK_MS 25000u  /* nothing of a task is waited for longer than this after its start, whatever step it is in (a last command may add 3 s) */
#define OBW_JP_BUSY_N 3u       /* how often in a task the same access point is asked again after "come back later" (1.2, 2.4, 3 s later) before the others get their turn */
#define OBW_JP_ROUNDS 2u       /* passes over the candidates; twice as many when one of them asked to come back */
#define OBW_JP_ROUND_MS 1500u  /* the pause before another pass */

/* What the code of a failed join says (spec appendix C; obw_join_retry has the ranges).
 * BUSY: 130 = 802.11 status 30, "refused temporarily, come back later": the access point still has us associated (management frame protection) and first asks
 * the old association whether it lives. Asked again 3.7 .. 4.3 s later it took the join in 8 of 9 cases (an earlier try was never made). 327 / 328 / 333 /
 * 387: the firmware had not ended its last command or still has a link the driver knows nothing of. Another access point is no better then, and there is no roaming back from a worse one. */
enum { OBW_JF_OTHER, OBW_JF_BUSY, OBW_JF_KEY };
OBW_INLINE u32 obw_join_class(u32 code)
{
    if (code == 130 || code == 327 || code == 328 || code == 333 || code == 387)
        return OBW_JF_BUSY;
    return obw_join_retry(code) ? OBW_JF_OTHER : OBW_JF_KEY;
}

struct obw_jp { /* one connect task; zeroed at its start, then start and pref are set */
    u64 start;
    u32 pref; /* the preferred band (OBW_PREF_*) */
    u32 cand, tried, bands; /* the candidate being joined; the ones that refused in this pass (bits), the bands a join failed on in it (bits) */
    u32 joins, round, keyTries, busy;
};
enum { OBW_JN_END, OBW_JN_JOIN };
/* A join of candidate p->cand ended with `code`: END, or JOIN with p->cand = the next one and *wait = ms until it may start. provenKey: this network's key has
 * brought a link up in this boot, so a failed handshake is the radio's or the access point's fault, not the key's. */
OBW_INLINE u32 obw_jp_next(struct obw_jp *p, const struct obw_cand *c, u32 n, const struct obw_fail *t, u64 now, u32 code, int provenKey, u32 *wait)
{
    u32 cls = obw_join_class(code), at;
    u64 used = now - p->start;

    *wait = 0;
    if (p->cand >= n || n > 32)
        return OBW_JN_END;
    if (cls == OBW_JF_KEY && (!provenKey || p->keyTries++ >= 1))
        return OBW_JN_END; /* it is the same key for every access point, and each try is one more failed login */
    if (cls == OBW_JF_BUSY && p->busy < OBW_JP_BUSY_N) {
        *wait = (u32)obw_pause(1200, p->busy++, 3000);
        return used + *wait <= OBW_JP_START_MS ? OBW_JN_JOIN : OBW_JN_END;
    }
    p->tried |= 1u << p->cand;
    if (c[p->cand].band < 3)
        p->bands |= 1u << c[p->cand].band;
    at = obw_next_cand(c, n, p->pref, p->tried, p->bands, t, now);
    if (at >= n) {
        if (++p->round >= (p->busy ? 2 * OBW_JP_ROUNDS : OBW_JP_ROUNDS))
            return OBW_JN_END;
        p->tried = p->bands = 0;
        *wait = OBW_JP_ROUND_MS;
        at = obw_next_cand(c, n, p->pref, 0, 0, t, now);
    }
    if (used + *wait > OBW_JP_START_MS)
        return OBW_JN_END;
    p->cand = at;
    return OBW_JN_JOIN;
}
/* the end of a wait of `ms` that starts now, inside the task's own end */
OBW_INLINE u64 obw_jp_until(const struct obw_jp *p, u64 now, u32 ms) { return now + ms < p->start + OBW_JP_TASK_MS ? now + ms : p->start + OBW_JP_TASK_MS; }
/* is an access point that refused with `code` tried last for the next minute (obw_fail_note)? Not one that only asked to come back */
OBW_INLINE int obw_jp_note(u32 code) { return obw_join_class(code) == OBW_JF_OTHER; }

/* ---- the link watch ---- */
#define OBW_LW_STALL_MS 10000u /* frames wait for the chip and it completes none .. */
#define OBW_LW_STALL_N 4u      /* .. although this many were given to it since its last completion: one lost completion on an idle link is healed by the next frame's */
#define OBW_LW_AIR_MS 15000u   /* every frame ends without an acknowledgement and nothing is received */
#define OBW_LW_AIR_N 16u
enum { OBW_LW_OK, OBW_LW_STATE, OBW_LW_STALL, OBW_LW_AIR };   /* why the link counts as lost */
enum { OBW_LP_LINK, OBW_LP_NOLINK, OBW_LP_UNKNOWN };          /* what the firmware's link status said */
struct obw_lw {
    u64 doneAt, goodAt;
    u32 done, good, rx, fail0, bad, sent0;
};
OBW_INLINE void obw_lw_start(struct obw_lw *w, u64 now, u32 sent, u32 done, u32 fail, u32 rx)
{
    memset(w, 0, sizeof *w);
    w->doneAt = w->goodAt = now;
    w->done = done;
    w->good = done - fail;
    w->rx = rx;
    w->fail0 = fail;
    w->sent0 = sent;
}
/* once a second while the link is up. fly: frames the chip has and has not completed; sent: frames given to it so far; done, fail: completions so far and the failed ones
 * among them; rx: frames received */
OBW_INLINE u32 obw_lw_tick(struct obw_lw *w, u64 now, u32 fly, u32 sent, u32 done, u32 fail, u32 rx)
{
    if (!fly || done != w->done) {
        w->doneAt = now;
        w->sent0 = sent;
    }
    w->done = done;
    if (rx != w->rx || done - fail != w->good) { /* something came in, or a frame was acknowledged */
        w->rx = rx;
        w->good = done - fail;
        w->goodAt = now;
        w->fail0 = fail;
    }
    if (now - w->doneAt >= OBW_LW_STALL_MS && sent - w->sent0 >= OBW_LW_STALL_N)
        return OBW_LW_STALL;
    if (now - w->goodAt >= OBW_LW_AIR_MS && fail - w->fail0 >= OBW_LW_AIR_N)
        return OBW_LW_AIR;
    return OBW_LW_OK;
}
/* the answer to a link status query (one every 5 s). The firmware's "not connected" (329) twice in a row ends the link; an answer that names no link and no reason
 * four times in a row does. Never while frames still get through: they are the better witness. */
OBW_INLINE u32 obw_lw_poll(struct obw_lw *w, u64 now, u32 answer)
{
    if (answer == OBW_LP_LINK) {
        w->bad = 0;
        return OBW_LW_OK;
    }
    w->bad += answer == OBW_LP_NOLINK ? 2u : 1u;
    return w->bad >= 4 && now - w->goodAt >= (answer == OBW_LP_NOLINK ? 5000u : 20000u) ? OBW_LW_STATE : OBW_LW_OK;
}
OBW_INLINE u32 obw_lp_answer(int ok, u32 status, int link_tlv)
{
    if (ok && status == 0 && link_tlv)
        return OBW_LP_LINK;
    return ok && (status == 326 || status == 329) ? OBW_LP_NOLINK : OBW_LP_UNKNOWN; /* 326 idle, 329 not connected */
}

/* ---- the ladder ----
 * Windows tries on its own: two tasks per attempt, a second attempt after 5..15 s, then one a minute without an end. The ladder adds what Windows does not do, and
 * only while the link is down, the radio is on, no connect task runs and it was not Windows (the user) that left the network:
 *   ASK     no connect task for a while although one is due: the IHV extension asks Windows to connect with the saved profile
 *   IFACE   tasks come and all fail: the firmware's station interface is stopped, configured and started again (what macOS does when the address changes)
 *   DEVICE  still nothing: the device restarts, with everything Windows remembers about it; the chip's function is reset on the way when EL2 offers it
 *   PROBE   the firmware does not answer and nothing here can reset it: it is asked again now and then
 * Every step has a pause that grows to a bound and none has a last time. */
#define OBW_SUP_WATCH 0x01u    /* bits of the registry value Supervise */
#define OBW_SUP_ASK 0x02u
#define OBW_SUP_IFACE 0x04u
#define OBW_SUP_DEVICE 0x08u
#define OBW_SUP_ALWAYS 0x10u   /* also after a disconnect that Windows asked for (a test machine nobody sits at) */
#define OBW_SUP_DEFAULT 0x0fu
#define OBW_SUP_QUIET_MS 75000u    /* Windows' own pause between two attempts is 60 s */
#define OBW_SUP_QUIET_CAP 300000u
#define OBW_SUP_IFACE_N 4u         /* failed tasks before the interface is restarted: two whole attempts of Windows */
#define OBW_SUP_DEV_MS 300000u     /* no device restart earlier than this after the link went, then 5, 10, 20, 40, 60 min apart */
#define OBW_SUP_DEV_CAP 3600000u
#define OBW_SUP_DEV_N 8u           /* failed tasks */
#define OBW_SUP_DEV_ASK 3u         /* or questions Windows did not answer with a task */
#define OBW_SUP_FAULT_MS 30000u    /* a firmware that is gone: at once, then 30 s, 1, 2, 4, 8, 10, 10 .. min apart */
#define OBW_SUP_FAULT_CAP 600000u
#define OBW_SUP_DEAF_MS 600000u    /* not one beacon from any access point */
#define OBW_SUP_GOOD_MS 60000u     /* a link that dies earlier was none */
#define OBW_SUP_WHY_MS 5000u       /* after a disconnect by Windows: the two questions whether a cable is the reason */
#define OBW_SUP_WHY2_MS 60000u
#define OBW_SUP_ELSE_MS 660000u    /* how long "Windows has its network over a cable" holds: two questions at the longest pause */
enum { OBW_SA_NONE, OBW_SA_ASK, OBW_SA_IFACE, OBW_SA_DEVICE, OBW_SA_PROBE, OBW_SA_WHY }; /* WHY: did Windows end the link because of a cable? */
struct obw_sup {
    u64 downAt, upAt, taskAt, askAt, ifaceAt, probeAt, elseAt, leftAt;
    u32 fails, ifaceFails, ifaces, asks, probes; /* fails: tasks that failed since the last good link; ifaceFails: since the interface's last restart */
    u32 asksSeen;                                /* questions while the wanted network was heard */
    u8 up, seen, left, whys;
};
struct obw_sup_in {
    u64 now, devAt;                           /* devAt: the last device restart in this boot */
    u32 devs;                                 /* device restarts since the last good link */
    u8 busy, radio, left, seen, known, air;   /* busy: a connect task or a leave runs; left: Windows asked for the disconnect; known: the driver knows which network
                                               * is wanted; seen: that network was heard in the last minutes; air: any access point was */
    u8 fault, reset;                          /* fault: the firmware does not answer; reset: a device restart can bring a dead firmware back */
};
OBW_INLINE void obw_sup_start(struct obw_sup *s, u64 now)
{
    memset(s, 0, sizeof *s);
    s->downAt = s->taskAt = now;
}
/* the link came up or went down */
OBW_INLINE void obw_sup_link(struct obw_sup *s, u64 now, int up)
{
    if (up && !s->up) {
        s->up = 1;
        s->upAt = now;
        s->asks = s->asksSeen = 0;
        s->elseAt = 0;
    } else if (!up && s->up) {
        s->up = 0;
        if (now - s->upAt >= OBW_SUP_GOOD_MS) {
            s->fails = s->ifaceFails = s->ifaces = 0;
            s->downAt = now;
        } else { /* it did not last: one more failure, and the time without a network goes on */
            s->fails++;
            s->ifaceFails++;
        }
        s->taskAt = now;
    }
}
OBW_INLINE void obw_sup_task(struct obw_sup *s, u64 now) /* Windows gave a connect task */
{
    s->taskAt = now;
    s->asks = s->asksSeen = 0;
    s->elseAt = 0;
}
/* the extension's answer to a question: Windows has its network over a cable. With its usual policy it then starts no Wi-Fi connection by itself and lets an existing one go, so
 * nothing is missing here: nothing counts toward a restart, and Windows is only asked now and then (the pause stays as long as it has become) */
OBW_INLINE void obw_sup_elsewhere(struct obw_sup *s, u64 now)
{
    if (s->up)
        return;
    s->downAt = now;
    s->elseAt = now ? now : 1;
    s->fails = s->ifaceFails = s->ifaces = s->asksSeen = 0;
}
OBW_INLINE void obw_sup_task_failed(struct obw_sup *s, u64 now, int key) /* not counted with a sign of a wrong key: no restart mends that */
{
    s->taskAt = now;
    if (!key) {
        s->fails++;
        s->ifaceFails++;
    }
}
/* a link that has lasted: the restarts so far no longer count (the glue clears its count) */
OBW_INLINE int obw_sup_good(const struct obw_sup *s, u64 now) { return s->up && now - s->upAt >= OBW_SUP_GOOD_MS; }

OBW_INLINE u32 obw_sup_tick(struct obw_sup *s, const struct obw_sup_in *in, u32 allow)
{
    u64 now = in->now, quiet;
    int may, want, wired = s->elseAt && now - s->elseAt < OBW_SUP_ELSE_MS;

    if (in->fault) {
        if (in->reset && (allow & OBW_SUP_DEVICE) && (!in->devs || now - in->devAt >= obw_pause(OBW_SUP_FAULT_MS, in->devs - 1, OBW_SUP_FAULT_CAP)))
            return OBW_SA_DEVICE;
        if (now - s->probeAt < obw_pause(5000, s->probes, 60000))
            return OBW_SA_NONE;
        s->probeAt = now;
        s->probes++;
        return OBW_SA_PROBE;
    }
    s->probes = 0;
    if (in->left && !s->left) {
        s->leftAt = now;
        s->whys = 0;
    }
    s->left = in->left;
    if (s->up || in->busy || !in->radio)
        return OBW_SA_NONE;
    if (in->left && !(allow & OBW_SUP_ALWAYS)) {
        /* Windows ended the link: the user did, or Windows itself because a cable was plugged in. The user's decision is left alone; the other one must not outlive the cable, so
         * the extension is asked twice which of the two it was. When it sees a cable, the glue forgets `left` (obw_sup_elsewhere) */
        if ((allow & OBW_SUP_ASK) && s->whys < 2 && now - s->leftAt >= (s->whys ? OBW_SUP_WHY2_MS : OBW_SUP_WHY_MS)) {
            s->whys++;
            return OBW_SA_WHY;
        }
        return OBW_SA_NONE;
    }
    if (in->seen && !s->seen) /* the network is heard again: what failed before it was gone says nothing about now */
        s->fails = s->ifaceFails = s->asksSeen = 0;
    s->seen = in->seen;
    /* the device: only when a network we want is there and does not come up, or when the radio hears nothing at all */
    may = !wired && (allow & OBW_SUP_DEVICE) && now - s->downAt >= OBW_SUP_DEV_MS && (!in->devs || now - in->devAt >= obw_pause(OBW_SUP_DEV_MS, in->devs - 1, OBW_SUP_DEV_CAP));
    want = (in->seen && (s->fails >= OBW_SUP_DEV_N || s->asksSeen >= OBW_SUP_DEV_ASK)) || (!in->air && now - s->downAt >= OBW_SUP_DEAF_MS);
    if (may && want)
        return OBW_SA_DEVICE;
    if (!wired && (allow & OBW_SUP_IFACE) &&
        ((in->seen && s->ifaceFails >= OBW_SUP_IFACE_N << (s->ifaces < 3 ? s->ifaces : 3)) ||
         (!in->air && now - s->downAt >= OBW_SUP_DEV_MS && now - s->ifaceAt >= obw_pause(OBW_SUP_DEV_MS, s->ifaces, OBW_SUP_DEV_CAP)))) {
        s->ifaceAt = now;
        s->ifaceFails = 0;
        s->ifaces++;
        return OBW_SA_IFACE;
    }
    /* the network of the last time is not heard but others are: it may be a hidden one, or Windows may know one of the others: asked now and then */
    quiet = in->known && !in->seen && in->air ? OBW_SUP_QUIET_CAP : obw_pause(OBW_SUP_QUIET_MS, s->asks, OBW_SUP_QUIET_CAP);
    if ((allow & OBW_SUP_ASK) && now - s->taskAt >= quiet && now - s->askAt >= quiet) {
        s->askAt = now;
        s->asks++;
        s->asksSeen += in->seen != 0;
        return OBW_SA_ASK;
    }
    return OBW_SA_NONE;
}

/* ---- the ring ----
 * OBW_RING_LINES registry values, each one line; the next loss has to explain itself after a night without a network, so what repeats is written at the 1st, 2nd, 3rd,
 * 4th, 8th, 16th .. time only. An access point is a 16-bit tag of its address: enough to tell two apart, not enough to name one. */
#define OBW_RING_LINES 256u
#define OBW_RING_LEN 140u
enum { OBW_RE_START, OBW_RE_STARTFAIL, OBW_RE_UP, OBW_RE_LOST, OBW_RE_JOIN, OBW_RE_TASKFAIL, OBW_RE_LEFT, OBW_RE_RADIO, OBW_RE_ASK, OBW_RE_IFACE, OBW_RE_DEVICE,
       OBW_RE_RESET, OBW_RE_FAULT, OBW_RE_ANSWERS, OBW_RE_STAGE, OBW_RE_STOP, OBW_RE_BEACON, OBW_RE_WIRED, OBW_RE_N };
OBW_INLINE const char *obw_ring_name(u32 ev)
{
    static const char *const name[OBW_RE_N] = {"start",     "start-failed",   "link-up",    "link-lost",        "join-refused", "task-failed", "disconnect-by-windows", "radio",      "ask-windows",
                                               "interface-restart", "device-restart", "chip-reset", "firmware-silent", "firmware-answers", "exec-stage",  "stop",                  "beacon-miss", "wired-network"};

    return ev < OBW_RE_N ? name[ev] : "?";
}
/* is the n-th (1, 2, ..) occurrence of something that repeats written? */
OBW_INLINE int obw_ring_nth(u32 n) { return n <= 4 || !(n & (n - 1)); }
OBW_INLINE u32 obw_ap_tag(const u8 *bssid)
{
    u32 h = obw_tag(OBW_TAG0, bssid, 6);

    return (h >> 16 ^ h) & 0xffffu;
}
struct obw_rec {
    u32 seq, boot, ev, code, band, chan, ap, a, b; /* band 0 / 1 / 2, 0xff: no access point belongs to the line; a, b: see the lines' writer */
    int rssi;
    u64 ms;                                        /* since the boot */
    u32 y, mo, d, h, mi, s;                        /* UTC; y 0: not known */
};
OBW_INLINE u32 obw_put_s(char *o, u32 at, u32 cap, const char *s)
{
    while (*s && at + 1 < cap)
        o[at++] = *s++;
    o[at] = 0;
    return at;
}
OBW_INLINE u32 obw_put_u(char *o, u32 at, u32 cap, u64 v, u32 width) /* decimal, at least `width` digits */
{
    char t[24];
    u32 n = 0;

    do
        t[n++] = (char)('0' + (u32)(v % 10));
    while ((v /= 10) != 0 && n < 20);
    while (n < width && n < 20)
        t[n++] = '0';
    while (n && at + 1 < cap)
        o[at++] = t[--n];
    o[at] = 0;
    return at;
}
OBW_INLINE u32 obw_put_code(char *o, u32 at, u32 cap, u32 v) /* a small number is a status or a count, a big one an NTSTATUS */
{
    static const char hex[] = "0123456789abcdef";
    char t[2] = {0, 0};
    u32 i;

    if (v <= 0xffffu)
        return obw_put_u(o, at, cap, v, 1);
    at = obw_put_s(o, at, cap, "0x");
    for (i = 0; i < 8; i++) {
        t[0] = hex[(v >> (28 - 4 * i)) & 15];
        at = obw_put_s(o, at, cap, t);
    }
    return at;
}
/* "#000123 b17 2026-12-23T17:26:31Z +12.345s link-lost code 0 ap 3f2a 5GHz ch 44 -61dBm a 12 b 0"; returns the length */
OBW_INLINE u32 obw_ring_line(char *o, u32 cap, const struct obw_rec *r)
{
    static const char *const band[3] = {" 2.4GHz ch ", " 5GHz ch ", " 6GHz ch "};
    static const char hex[] = "0123456789abcdef";
    u32 n, i;

    n = obw_put_s(o, 0, cap, "#");
    n = obw_put_u(o, n, cap, r->seq, 6);
    n = obw_put_s(o, n, cap, " b");
    n = obw_put_u(o, n, cap, r->boot, 1);
    if (r->y) {
        const u32 v[6] = {r->y, r->mo, r->d, r->h, r->mi, r->s};

        for (i = 0; i < 6; i++) {
            n = obw_put_s(o, n, cap, i == 0 ? " " : i < 3 ? "-" : i == 3 ? "T" : ":");
            n = obw_put_u(o, n, cap, v[i], i ? 2 : 4);
        }
        n = obw_put_s(o, n, cap, "Z");
    }
    n = obw_put_s(o, n, cap, " +");
    n = obw_put_u(o, n, cap, r->ms / 1000, 1);
    n = obw_put_s(o, n, cap, ".");
    n = obw_put_u(o, n, cap, r->ms % 1000, 3);
    n = obw_put_s(o, n, cap, "s ");
    n = obw_put_s(o, n, cap, obw_ring_name(r->ev));
    n = obw_put_s(o, n, cap, " code ");
    n = obw_put_code(o, n, cap, r->code);
    if (r->band < 3) {
        char t[8] = " ap ";

        n = obw_put_s(o, n, cap, t);
        for (i = 0; i < 4; i++)
            t[i] = hex[(r->ap >> (12 - 4 * i)) & 15];
        t[4] = 0;
        n = obw_put_s(o, n, cap, t);
        n = obw_put_s(o, n, cap, band[r->band]);
        n = obw_put_u(o, n, cap, r->chan, 1);
        n = obw_put_s(o, n, cap, r->rssi < 0 ? " -" : " ");
        n = obw_put_u(o, n, cap, (u32)(r->rssi < 0 ? -r->rssi : r->rssi), 1);
        n = obw_put_s(o, n, cap, "dBm");
    }
    n = obw_put_s(o, n, cap, " a ");
    n = obw_put_u(o, n, cap, r->a, 1);
    n = obw_put_s(o, n, cap, " b ");
    return obw_put_u(o, n, cap, r->b, 1);
}

#endif
