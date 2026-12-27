// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* obwlan's supervision, pure (win/network/obwlan-n1/core/obwlan_sup.h): the join plan against the refusals of 2026-12-22, the link watch, the ladder on a simulated
 * clock (Windows' own attempts at the times of a saved log, a night without a network, a dead firmware), the ring's lines. */
#include "../../win/network/obwlan-n1/core/obwlan_sup.h"
#include <assert.h>
#include <stdio.h>

/* ---- the join plan on a simulated radio ---- */
struct ap { u32 code[8]; u32 took; }; /* the answers of one candidate, one after the other (the last one repeats); took: ms until an answer */
struct run { u32 up, cand, joins; u64 end; u32 order[64]; };
static struct run task(const struct obw_cand *c, struct ap *a, u32 n, u32 pref, struct obw_fail *t, u64 at, int proven)
{
    struct obw_jp p;
    struct run r;
    u32 seen[32] = {0};
    u64 now = at;

    memset(&p, 0, sizeof p);
    memset(&r, 0, sizeof r);
    p.start = at;
    p.cand = obw_pick_cand(c, n, pref, t, now);
    for (;;) {
        u32 k = seen[p.cand] < 7 ? seen[p.cand]++ : 7, code, wait = 7;

        while (k && !a[p.cand].code[k])
            k--;
        code = a[p.cand].code[k];
        r.order[r.joins++] = p.cand;
        assert(r.joins < 64);
        now += a[p.cand].took;
        if (code == 1000) { /* 1000 = the link comes up */
            r.up = 1;
            break;
        }
        if (obw_jp_note(code))
            obw_fail_note(t, c[p.cand].bssid, now + 60000);
        if (obw_jp_next(&p, c, n, t, now, code, proven, &wait) == OBW_JN_END)
            break;
        now += wait;
        assert(now - at <= OBW_JP_START_MS);
    }
    r.cand = p.cand;
    r.end = now - at;
    return r;
}

static void test_join(void)
{
    /* the lists of 2026-12-22, addresses replaced: near 5, near 6, near 2.4, far 6, far 2.4, far 5 GHz */
    static const struct obw_cand d[6] = {{{5, 0, 0, 0, 0, 1}, 1, -44}, {{5, 0, 0, 0, 0, 2}, 2, -34}, {{5, 0, 0, 0, 0, 3}, 0, -50},
                                         {{5, 0, 0, 0, 0, 4}, 2, -61}, {{5, 0, 0, 0, 0, 5}, 0, -54}, {{5, 0, 0, 0, 0, 6}, 1, -68}};
    struct obw_fail t[OBW_FAIL_N];
    struct obw_jp p;
    struct run r;
    u32 wait, i;

    assert(obw_join_class(130) == OBW_JF_BUSY && obw_join_class(333) == OBW_JF_BUSY && obw_join_class(137) == OBW_JF_OTHER && obw_join_class(308) == OBW_JF_OTHER &&
           obw_join_class(0) == OBW_JF_OTHER && obw_join_class(15) == OBW_JF_KEY && obw_join_class(362) == OBW_JF_KEY);
    assert(obw_jp_note(137) && obw_jp_note(0) && !obw_jp_note(130) && !obw_jp_note(15));

    { /* after a reboot the near access point says "come back later" once or twice: the task stays with it and has the link in a few seconds */
        struct ap a[6] = {{{130, 130, 1000}, 50}, {{137}, 200}, {{1000}, 200}, {{308}, 1500}, {{1000}, 200}, {{1000}, 200}};

        memset(t, 0, sizeof t);
        r = task(d, a, 6, OBW_PREF_5, t, 1000, 0);
        assert(r.up && r.cand == 0 && r.joins == 3 && r.end == 1200 + 2400 + 150 && !obw_fail_is(t, d[0].bssid, 1000 + r.end));
    }
    { /* it never comes to an end with it: three more tries, then the next candidate */
        struct ap a[6] = {{{130}, 50}, {{1000}, 200}, {{137}, 200}, {{137}, 200}, {{137}, 200}, {{137}, 200}};

        memset(t, 0, sizeof t);
        r = task(d, a, 6, OBW_PREF_5, t, 1000, 0);
        assert(r.up && r.cand == 1 && r.joins == 5 && r.end < 8000);
    }
    { /* 2026-12-22 00:07Z with 6 GHz preferred: near 6 GHz refuses with 137, the far one times out; 5 GHz takes it at once */
        struct ap a[6] = {{{1000}, 200}, {{137}, 200}, {{137}, 200}, {{308}, 1500}, {{137}, 200}, {{137}, 200}};

        memset(t, 0, sizeof t);
        r = task(d, a, 6, OBW_PREF_6, t, 1000, 0);
        assert(r.up && r.cand == 0 && r.joins == 2 && r.end == 400);
    }
    { /* everything refuses: every candidate twice, inside the time Windows gives a task */
        struct ap a[6] = {{{137}, 200}, {{137}, 200}, {{134}, 1600}, {{308}, 1900}, {{1}, 1900}, {{137}, 200}};
        u32 n[6] = {0};

        memset(t, 0, sizeof t);
        r = task(d, a, 6, OBW_PREF_5, t, 1000, 0);
        assert(!r.up && r.end <= OBW_JP_START_MS + OBW_JP_JOIN_MS && r.joins >= 11 && r.joins <= 12);
        for (i = 0; i < r.joins; i++)
            n[r.order[i]]++;
        for (i = 0; i < 6; i++)
            assert(n[i] >= 1 && n[i] <= 2);
    }
    { /* no access point answers at all (8 s each): it ends in time for Windows' 30 s */
        struct ap a[6] = {{{0}, 8000}, {{0}, 8000}, {{0}, 8000}, {{0}, 8000}, {{0}, 8000}, {{0}, 8000}};

        memset(t, 0, sizeof t);
        r = task(d, a, 6, OBW_PREF_5, t, 1000, 0);
        assert(!r.up && r.joins == 2 && r.end == 16000);
    }
    { /* one candidate only, and it recovers within the task */
        struct ap a[1] = {{{137, 1000}, 200}};

        memset(t, 0, sizeof t);
        r = task(d, a, 1, OBW_PREF_5, t, 1000, 0);
        assert(r.up && r.joins == 2 && r.end == 200 + OBW_JP_ROUND_MS + 200);
    }
    { /* a wrong key: one login and the end. A key that has worked in this boot: one more access point is asked, not a third */
        struct ap a[6] = {{{15}, 900}, {{15}, 900}, {{15}, 900}, {{15}, 900}, {{15}, 900}, {{15}, 900}};

        memset(t, 0, sizeof t);
        r = task(d, a, 6, OBW_PREF_5, t, 1000, 0);
        assert(!r.up && r.joins == 1);
        r = task(d, a, 6, OBW_PREF_5, t, 1000, 1);
        assert(!r.up && r.joins == 2 && r.order[0] != r.order[1]);
    }
    memset(&p, 0, sizeof p); /* nonsense from the outside ends the task */
    memset(t, 0, sizeof t);
    p.cand = 6;
    assert(obw_jp_next(&p, d, 6, t, 0, 137, 0, &wait) == OBW_JN_END);
    p.cand = 0;
    assert(obw_jp_next(&p, d, 0, t, 0, 137, 0, &wait) == OBW_JN_END && obw_jp_next(&p, d, 33, t, 0, 137, 0, &wait) == OBW_JN_END);
    p.start = 0; /* too late for another join, whatever the reason */
    assert(obw_jp_next(&p, d, 6, t, OBW_JP_START_MS + 1, 137, 0, &wait) == OBW_JN_END && obw_jp_next(&p, d, 6, t, OBW_JP_START_MS, 130, 0, &wait) == OBW_JN_END);
    p.start = 1000; /* every wait ends inside the task */
    assert(obw_jp_until(&p, 1000, 8000) == 9000 && obw_jp_until(&p, 20000, 8000) == 26000 && obw_jp_until(&p, 40000, 8000) == 26000);
    assert(obw_pause(1200, 0, 3000) == 1200 && obw_pause(1200, 1, 3000) == 2400 && obw_pause(1200, 2, 3000) == 3000 && obw_pause(1200, 4000000000u, 3000) == 3000);
}

/* ---- the link watch ---- */
static void test_link(void)
{
    struct obw_lw w;
    u32 i, sent = 100, done = 100, fail = 5, rx = 1000, r;
    u64 now = 50000;

    obw_lw_start(&w, now, sent, done, fail, rx);
    for (i = 0; i < 100; i++) /* an idle link says nothing against itself */
        assert(obw_lw_tick(&w, now += 1000, 0, sent, done, fail, rx) == OBW_LW_OK);
    for (i = 0; i < 100; i++) /* traffic */
        assert(obw_lw_tick(&w, now += 1000, 3, sent += 20, done += 20, fail += 2, rx += 30) == OBW_LW_OK);
    /* the chip completes nothing any more */
    for (i = 1; (r = obw_lw_tick(&w, now += 1000, 40, sent += 2, done, fail, rx)) == OBW_LW_OK; i++)
        ;
    assert(r == OBW_LW_STALL && i == OBW_LW_STALL_MS / 1000);
    /* one completion is lost and nothing more is sent: an idle link stays; it goes when more frames get no answer either */
    obw_lw_start(&w, now, sent, done, fail, rx);
    for (i = 0; i < 1000; i++)
        assert(obw_lw_tick(&w, now += 1000, 1, sent + 1, done, fail, rx) == OBW_LW_OK);
    assert(obw_lw_tick(&w, now += 1000, 3, sent + 3, done, fail, rx) == OBW_LW_OK && obw_lw_tick(&w, now += 1000, 4, sent + 4, done, fail, rx) == OBW_LW_STALL);
    /* a completion in between starts the time again */
    obw_lw_start(&w, now, sent, done, fail, rx);
    for (i = 0; i < 60; i++)
        assert(obw_lw_tick(&w, now += 1000, 40, sent += 5, i % 9 ? done : ++done, fail, rx) == OBW_LW_OK);
    /* the access point is gone: every frame fails, nothing comes in */
    obw_lw_start(&w, now, sent, done, fail, rx);
    for (i = 1; done += 2, fail += 2, (r = obw_lw_tick(&w, now += 1000, 1, sent += 2, done, fail, rx)) == OBW_LW_OK; i++)
        ;
    assert(r == OBW_LW_AIR && i == OBW_LW_AIR_MS / 1000);
    /* one received frame is enough to go on */
    obw_lw_start(&w, now, sent, done, fail, rx);
    for (i = 0; i < 100; i++) {
        done += 2;
        fail += 2;
        assert(obw_lw_tick(&w, now += 1000, 1, sent += 2, done, fail, i % 14 ? rx : ++rx) == OBW_LW_OK);
    }
    /* few failures prove nothing */
    obw_lw_start(&w, now, sent, done, fail, rx);
    for (i = 0; i < OBW_LW_AIR_N - 1; i++)
        assert(obw_lw_tick(&w, now += 5000, 0, ++sent, ++done, ++fail, rx) == OBW_LW_OK);
    /* the counters may wrap */
    obw_lw_start(&w, now, 0, 0xfffffff0u, 0, 0xfffffffeu);
    for (i = 0; i < 40; i++)
        assert(obw_lw_tick(&w, now += 1000, 1, i, 0xfffffff0u + i, 0, 0xfffffffeu + i) == OBW_LW_OK);

    /* the firmware's own word */
    assert(obw_lp_answer(1, 0, 1) == OBW_LP_LINK && obw_lp_answer(1, 329, 0) == OBW_LP_NOLINK && obw_lp_answer(1, 0, 0) == OBW_LP_UNKNOWN &&
           obw_lp_answer(0, 0xffff, 0) == OBW_LP_UNKNOWN && obw_lp_answer(0, 329, 0) == OBW_LP_UNKNOWN);
    obw_lw_start(&w, now, 0, 0, 0, 0);
    assert(obw_lw_poll(&w, now += 5000, OBW_LP_NOLINK) == OBW_LW_OK && obw_lw_poll(&w, now += 5000, OBW_LP_LINK) == OBW_LW_OK);
    assert(obw_lw_poll(&w, now += 5000, OBW_LP_NOLINK) == OBW_LW_OK && obw_lw_poll(&w, now += 5000, OBW_LP_NOLINK) == OBW_LW_STATE);
    obw_lw_start(&w, now, 0, 0, 0, 0); /* not while frames get through */
    for (i = 0; i < 20; i++) {
        assert(obw_lw_tick(&w, now += 1000, 0, i, i, 0, i) == OBW_LW_OK);
        assert(obw_lw_poll(&w, now, OBW_LP_NOLINK) == OBW_LW_OK && obw_lw_poll(&w, now, OBW_LP_UNKNOWN) == OBW_LW_OK);
    }
    obw_lw_start(&w, now, 0, 0, 0, 0);
    for (i = 1; obw_lw_poll(&w, now += 5000, OBW_LP_UNKNOWN) == OBW_LW_OK; i++)
        ;
    assert(i == 4);
}

/* ---- the ladder on a simulated clock, one tick a second ---- */
struct sim {
    struct obw_sup s;
    struct obw_sup_in in;
    u32 allow, n[6], insts;
    u64 at[6][4096];
};
static struct sim S;
static void sim_new(u64 now, u32 allow)
{
    memset(&S, 0, sizeof S);
    obw_sup_start(&S.s, now);
    S.in.now = now;
    S.in.radio = 1;
    S.allow = allow;
}
static u32 step(void) /* one second; the device restarts as the glue does it */
{
    u32 a;

    S.in.now += 1000;
    a = obw_sup_tick(&S.s, &S.in, S.allow);
    if (S.n[a] < 4096)
        S.at[a][S.n[a]] = S.in.now;
    S.n[a]++;
    if (a == OBW_SA_DEVICE) {
        S.in.devs++;
        S.in.devAt = S.in.now;
        S.insts++;
        obw_sup_start(&S.s, S.in.now + 1000);
    }
    return a;
}
static void run_s(u32 s)
{
    while (s--)
        (void)step();
}
/* Windows' attempts as in the driver log of the boot 2026-12-22 01:01Z: connect tasks 12.4, 16.8, 27.6, 32.0, 46.6, 52.4, 116.9, 121.2 s after the kernel's start, then every
 * 60 s; every one fails */
static void windows(u64 t0, u32 seconds)
{
    static const u32 first[8] = {12, 17, 28, 32, 47, 52, 117, 121};
    u32 i, k = 0;

    for (i = 0; i < seconds; i++) {
        u64 t = (S.in.now - t0) / 1000;

        if ((k < 8 && t >= first[k]) || (k >= 8 && t >= 121 + 60 * (k - 7))) {
            k++;
            S.in.known = S.in.seen = S.in.air = 1;
            obw_sup_task(&S.s, S.in.now);
            obw_sup_task_failed(&S.s, S.in.now, 0);
        }
        (void)step();
    }
}

static void test_ladder(void)
{
    u32 i;

    /* a boot that connects at the third task: nothing is done */
    sim_new(0, OBW_SUP_DEFAULT);
    S.in.air = 1;
    windows(0, 28);
    obw_sup_task(&S.s, S.in.now);
    obw_sup_link(&S.s, S.in.now, 1);
    run_s(86400);
    assert(S.n[OBW_SA_NONE] == 28 + 86400 && obw_sup_good(&S.s, S.in.now));

    /* a night in which every access point refuses. The interface is restarted after the 4th failed task, then after 8, 16, 32 more; the device after 5 min and then
     * 5, 10, 20, 40, 60, 60 .. min later; Windows is never asked, because it tries by itself */
    sim_new(0, OBW_SUP_DEFAULT);
    windows(0, 12 * 3600);
    assert(S.n[OBW_SA_ASK] == 0 && S.n[OBW_SA_IFACE] >= 1 && S.at[OBW_SA_IFACE][0] <= 60000);
    assert(S.n[OBW_SA_DEVICE] >= 12 && S.n[OBW_SA_DEVICE] <= 16 && S.at[OBW_SA_DEVICE][0] >= 300000);
    for (i = 1; i < S.n[OBW_SA_DEVICE]; i++) {
        u64 d = S.at[OBW_SA_DEVICE][i] - S.at[OBW_SA_DEVICE][i - 1];

        assert(d >= obw_pause(300000, i - 1, 3600000) && d <= 3600000u + 600000u); /* the pauses grow to an hour and stay there: there is always a next one */
    }

    /* Windows does not try although the network is there: it is asked after 75 s, 150 s, 300 s, 300 s ..; after the third question the device restarts */
    sim_new(0, OBW_SUP_DEFAULT);
    S.in.known = S.in.seen = S.in.air = 1;
    run_s(74);
    assert(S.n[OBW_SA_ASK] == 0);
    run_s(3600);
    assert(S.at[OBW_SA_ASK][0] == 75000 && S.at[OBW_SA_ASK][1] == 225000 && S.at[OBW_SA_ASK][2] == 525000 && S.at[OBW_SA_DEVICE][0] == 526000 && S.n[OBW_SA_DEVICE] >= 3);

    /* without the device step it goes on asking for ever */
    sim_new(0, OBW_SUP_ASK);
    S.in.known = S.in.seen = S.in.air = 1;
    run_s(86400);
    assert(S.n[OBW_SA_DEVICE] == 0 && S.n[OBW_SA_IFACE] == 0 && S.n[OBW_SA_ASK] >= 86400 / 300 - 1);

    /* the network is not heard, others are (the laptop is somewhere else, or the network hides its name): nothing is restarted, Windows is asked every five minutes */
    sim_new(0, OBW_SUP_DEFAULT);
    S.in.known = S.in.air = 1;
    run_s(86400);
    assert(S.n[OBW_SA_DEVICE] == 0 && S.n[OBW_SA_IFACE] == 0 && S.n[OBW_SA_ASK] == 86400 / 300);

    /* it comes into reach after hours: Windows gets its time, no restart at that moment, whatever was asked or failed before */
    S.in.seen = 1;
    i = S.n[OBW_SA_DEVICE];
    run_s(400);
    assert(S.n[OBW_SA_DEVICE] == i);
    sim_new(0, OBW_SUP_DEFAULT);
    windows(0, 1200);
    S.in.seen = 0;
    run_s(7200);
    i = S.n[OBW_SA_DEVICE];
    S.in.seen = 1;
    run_s(200);
    assert(S.n[OBW_SA_DEVICE] == i);

    /* no network was ever named (no profile): the question only */
    sim_new(0, OBW_SUP_DEFAULT);
    S.in.air = 1;
    run_s(86400);
    assert(S.n[OBW_SA_DEVICE] == 0 && S.n[OBW_SA_IFACE] == 0 && S.n[OBW_SA_ASK] > 200);

    /* Windows has its network over a cable and says so at every question: nothing is restarted, also when nobody scans any more; a firmware that is gone is still mended */
    for (i = 0; i < 4; i++) {
        u32 h, n, q = 0;

        sim_new(0, OBW_SUP_DEFAULT);
        S.in.known = S.in.seen = S.in.air = !(i & 1);
        for (h = 0; h < 86400; h++)
            if (step() == OBW_SA_ASK && !(i >= 2 && q++ % 2)) /* also when every second answer is lost */
                obw_sup_elsewhere(&S.s, S.in.now);
        assert(S.n[OBW_SA_DEVICE] == 0 && S.n[OBW_SA_IFACE] == 0 && S.n[OBW_SA_ASK] >= 86400 / 300 - 2);
        S.in.fault = 1;
        run_s(100);
        assert(S.n[OBW_SA_PROBE] > 0);
        S.in.fault = 0;
        /* the cable goes and Windows gives no task: the ladder is back after a while, with its usual pauses */
        n = S.n[OBW_SA_DEVICE];
        S.in.known = S.in.seen = S.in.air = 1;
        run_s(600);
        assert(S.n[OBW_SA_DEVICE] == n);
        run_s(1500);
        assert(S.n[OBW_SA_DEVICE] > n && S.n[OBW_SA_DEVICE] <= n + 3);
    }
    sim_new(0, OBW_SUP_DEFAULT);
    S.in.known = S.in.seen = S.in.air = 1;
    run_s(80);
    obw_sup_elsewhere(&S.s, S.in.now);
    obw_sup_task(&S.s, S.in.now); /* Windows wants Wi-Fi again: a refusal counts as always */
    for (i = 0; i < OBW_SUP_IFACE_N; i++)
        obw_sup_task_failed(&S.s, S.in.now, 0);
    run_s(2);
    assert(S.n[OBW_SA_IFACE] == 1);
    obw_sup_link(&S.s, S.in.now, 1);
    obw_sup_elsewhere(&S.s, S.in.now); /* a late answer does not touch a link */
    assert(S.s.up && !S.s.elseAt);

    /* not one beacon: the interface after 5 min, the device after 10 */
    sim_new(0, OBW_SUP_DEFAULT);
    run_s(700);
    assert(S.n[OBW_SA_IFACE] >= 1 && S.at[OBW_SA_IFACE][0] == 300000 && S.n[OBW_SA_DEVICE] == 1 && S.at[OBW_SA_DEVICE][0] == 600000);

    /* the user's own decisions: only two questions why, and nothing else */
    sim_new(0, OBW_SUP_DEFAULT);
    S.in.known = S.in.seen = S.in.air = S.in.left = 1;
    run_s(86400);
    assert(S.n[OBW_SA_NONE] == 86398 && S.n[OBW_SA_WHY] == 2 && S.at[OBW_SA_WHY][0] == 6000 && S.at[OBW_SA_WHY][1] == 61000);
    S.in.left = 0; /* a link, and Windows ends it again: asked again */
    run_s(2);
    S.in.left = 1;
    run_s(100);
    assert(S.n[OBW_SA_WHY] == 4);
    sim_new(0, OBW_SUP_DEFAULT & ~OBW_SUP_ASK);
    S.in.known = S.in.seen = S.in.air = S.in.left = 1;
    run_s(86400);
    assert(S.n[OBW_SA_NONE] == 86400);
    sim_new(0, OBW_SUP_DEFAULT);
    S.in.known = S.in.seen = S.in.air = S.in.left = 1;
    run_s(10);
    S.allow |= OBW_SUP_ALWAYS;
    run_s(100);
    assert(S.n[OBW_SA_ASK] == 1 && S.n[OBW_SA_WHY] == 1);
    S.in.radio = 0;
    run_s(86400);
    assert(S.n[OBW_SA_ASK] == 1 && S.n[OBW_SA_DEVICE] == 0);
    sim_new(0, 0); /* everything switched off */
    S.in.known = S.in.seen = S.in.air = 1;
    run_s(86400);
    assert(S.n[OBW_SA_NONE] == 86400);
    sim_new(0, OBW_SUP_DEFAULT); /* while a task runs or a leave is under way */
    S.in.known = S.in.seen = S.in.air = S.in.busy = 1;
    run_s(86400);
    assert(S.n[OBW_SA_NONE] == 86400);

    /* a wrong key: no restart */
    sim_new(0, OBW_SUP_DEFAULT);
    S.in.known = S.in.seen = S.in.air = 1;
    for (i = 0; i < 1440; i++) {
        obw_sup_task(&S.s, S.in.now);
        obw_sup_task_failed(&S.s, S.in.now, 1);
        run_s(60);
    }
    assert(S.n[OBW_SA_NONE] == 86400);

    /* a link that comes up and dies again after 20 s counts as a failure each time */
    sim_new(0, OBW_SUP_DEFAULT);
    S.in.known = S.in.seen = S.in.air = 1;
    for (i = 0; i < 20; i++) {
        obw_sup_task(&S.s, S.in.now);
        obw_sup_link(&S.s, S.in.now, 1);
        run_s(20);
        assert(!obw_sup_good(&S.s, S.in.now));
        obw_sup_link(&S.s, S.in.now, 0);
        run_s(10);
    }
    assert(S.n[OBW_SA_IFACE] >= 1 && S.n[OBW_SA_DEVICE] >= 1);
    /* one that has lasted clears the count */
    obw_sup_link(&S.s, S.in.now, 1);
    run_s(61);
    assert(obw_sup_good(&S.s, S.in.now));
    obw_sup_link(&S.s, S.in.now, 0);
    assert(S.s.fails == 0 && S.s.downAt == S.in.now);

    /* the firmware does not answer. Nothing can reset it: it is asked again after 5 s, 10, 20, 40, 60, 60 .. s, for ever, and the device stays */
    sim_new(100000, OBW_SUP_DEFAULT);
    obw_sup_link(&S.s, S.in.now, 1);
    S.in.fault = 1;
    run_s(3600);
    assert(S.n[OBW_SA_DEVICE] == 0 && S.n[OBW_SA_PROBE] >= 60 && S.n[OBW_SA_PROBE] <= 65 && S.at[OBW_SA_PROBE][0] == 101000 && S.at[OBW_SA_PROBE][1] == 111000);
    S.in.fault = 0; /* it answers again */
    run_s(10);
    assert(S.s.probes == 0);
    /* a reset is offered: at once, then with growing pauses up to ten minutes */
    sim_new(100000, OBW_SUP_DEFAULT);
    S.in.fault = S.in.reset = 1;
    run_s(12 * 3600);
    assert(S.at[OBW_SA_DEVICE][0] == 101000 && S.at[OBW_SA_DEVICE][1] == 131000 && S.at[OBW_SA_DEVICE][2] == 191000 && S.n[OBW_SA_DEVICE] >= 70 && S.n[OBW_SA_DEVICE] <= 80);
    for (i = 8; i < S.n[OBW_SA_DEVICE]; i++)
        assert(S.at[OBW_SA_DEVICE][i] - S.at[OBW_SA_DEVICE][i - 1] == OBW_SUP_FAULT_CAP);
}

/* ---- the ring ---- */
static void test_ring(void)
{
    struct obw_rec r;
    char o[OBW_RING_LEN], z[12];
    u32 i, k = 0, n;

    memset(&r, 0, sizeof r);
    r.seq = 123;
    r.boot = 17;
    r.ev = OBW_RE_LOST;
    r.ap = 0x3f2a;
    r.band = 1;
    r.chan = 44;
    r.rssi = -61;
    r.a = 12;
    r.ms = 12345;
    r.y = 2026;
    r.mo = 12;
    r.d = 3;
    r.h = 7;
    r.mi = 26;
    r.s = 1;
    n = obw_ring_line(o, sizeof o, &r);
    assert(n == strlen(o) && !strcmp(o, "#000123 b17 2026-12-03T07:26:01Z +12.345s link-lost code 0 ap 3f2a 5GHz ch 44 -61dBm a 12 b 0"));
    r.y = 0;
    r.band = 0xff;
    r.ev = OBW_RE_START;
    r.ms = 7;
    (void)obw_ring_line(o, sizeof o, &r);
    assert(!strcmp(o, "#000123 b17 +0.007s start code 0 a 12 b 0"));
    r.code = 0xc00000b5u;
    (void)obw_ring_line(o, sizeof o, &r);
    assert(!strcmp(o, "#000123 b17 +0.007s start code 0xc00000b5 a 12 b 0"));
    r.seq = r.boot = r.code = r.a = r.b = r.chan = 0xffffffffu; /* the longest line there is stays inside its buffer */
    r.ms = ~0ull;
    r.y = r.mo = r.d = r.h = r.mi = r.s = 0xffffffffu;
    r.band = 2;
    r.rssi = -2147483647;
    for (i = 0; i < OBW_RE_N; i++) {
        r.ev = i;
        n = obw_ring_line(o, sizeof o, &r);
        assert(n < sizeof o && o[n] == 0 && n == strlen(o));
        assert(obw_ring_name(i)[0] && strcmp(obw_ring_name(i), "?") && !strchr(obw_ring_name(i), ' '));
    }
    assert(!strcmp(obw_ring_name(OBW_RE_N), "?"));
    memset(z, 'x', sizeof z);
    assert(obw_ring_line(z, 10, &r) == 9 && z[9] == 0 && z[10] == 'x');
    for (i = 1; i <= 720; i++) /* a night of attempts, one a minute: few lines, and the first ones are kept */
        k += (u32)obw_ring_nth(i);
    assert(k == 11 && obw_ring_nth(1) && obw_ring_nth(3) && !obw_ring_nth(5) && obw_ring_nth(512));
    assert(obw_ap_tag((const u8 *)"\1\2\3\4\5\6") != obw_ap_tag((const u8 *)"\1\2\3\4\5\7") && obw_ap_tag((const u8 *)"\1\2\3\4\5\6") <= 0xffff);
}

int main(void)
{
    test_join();
    test_link();
    test_ladder();
    test_ring();
    puts("obwlan_host sup: ALL PASS");
    return 0;
}
