// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_skip.c - the skip / refusal ledger table (agxumd_skip.h).  Portable C, no Windows headers: counters are atomic where the compiler gives an atomic (MSVC intrinsic or the GCC builtin). */
#include <stdio.h>
#include <string.h>
#include "agxumd_skip.h"
#if defined(_MSC_VER)
#include <intrin.h>
#define SK_ADD(p, n) ((void)_InterlockedExchangeAdd64((volatile __int64 *)(p), (__int64)(n)))
#define SK_LOAD(p) ((unsigned long long)*(volatile __int64 *)(p))
__declspec(dllimport) void __stdcall Sleep(unsigned long ms);   /* kernel32; this file takes no Windows header */
/* CPUBURN.md: the lock was a bare spin; a holder preempted on a busy guest kept every waiter spinning a whole quantum. A short spin, then the waiter sleeps */
#define SK_LOCK(l) do { unsigned sk_n_ = 0; while (_InterlockedCompareExchange((volatile long *)(l), 1, 0) != 0) { if (++sk_n_ >= 64u) Sleep(1); } } while (0)
#define SK_UNLOCK(l) ((void)_InterlockedExchange((volatile long *)(l), 0))
#else
#define SK_ADD(p, n) ((void)__atomic_fetch_add((p), (unsigned long long)(n), __ATOMIC_RELAXED))
#define SK_LOAD(p) __atomic_load_n((p), __ATOMIC_RELAXED)
#define SK_LOCK(l) while (__atomic_exchange_n((l), 1, __ATOMIC_ACQUIRE) != 0) { }   /* host tests only (the Windows UMD is the MSVC branch) */
#define SK_UNLOCK(l) __atomic_store_n((l), 0, __ATOMIC_RELEASE)
#endif

#define SK_KEY_MAX 56
static unsigned long long g_cnt[AGX_SK_COUNT];
static unsigned long long g_gen;
static struct { char key[SK_KEY_MAX]; unsigned long long n; } g_dyn[AGX_SKIP_DYN_MAX];
static unsigned g_ndyn;
static unsigned long long g_other;
#if defined(_MSC_VER)
static long g_lock;
#else
static int g_lock;
#endif

static const char *const g_names[AGX_SK_COUNT] = {
    "none",
#define X(e, s) s,
    AGX_SKIP_CODES(X)
#undef X
};

const char *agx_skip_name(int code)
{
    return code > 0 && code < AGX_SK_COUNT ? g_names[code] : "none";
}

void agx_skip_note_n(int code, unsigned n)
{
    if (code <= 0 || code >= AGX_SK_COUNT || !n)
        return;
    SK_ADD(&g_cnt[code], n);
    SK_ADD(&g_gen, 1);
}

void agx_skip_note(int code)
{
    agx_skip_note_n(code, 1u);
}

void agx_skip_slug(const char *why, char *out, size_t cap)
{
    size_t n = 0;
    int pend = 0;

    if (!cap)
        return;
    for (; why && *why && n < 28u && n + 1 < cap; why++) {
        char c = *why;

        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            if (pend && n)
                out[n++] = '_';
            pend = 0;
            if (n + 1 < cap)
                out[n++] = c;
        } else {
            pend = 1;
        }
    }
    if (!n && cap > 4) {                    /* nothing usable: "none" */
        memcpy(out, "none", 4);
        n = 4;
    }
    out[n] = 0;
}

void agx_skip_note_why(int code, const char *why)
{
    char slug[32], key[SK_KEY_MAX];
    unsigned i;

    if (code <= 0 || code >= AGX_SK_COUNT)
        return;
    agx_skip_slug(why, slug, sizeof slug);
    snprintf(key, sizeof key, "%s:%s", g_names[code], slug);
    SK_LOCK(&g_lock);
    for (i = 0; i < g_ndyn; i++)
        if (strcmp(g_dyn[i].key, key) == 0)
            break;
    if (i == g_ndyn && g_ndyn < AGX_SKIP_DYN_MAX) {
        memcpy(g_dyn[i].key, key, sizeof key);
        g_dyn[i].n = 0;
        g_ndyn++;
    }
    if (i < g_ndyn)
        g_dyn[i].n++;
    else
        g_other++;
    SK_UNLOCK(&g_lock);
    SK_ADD(&g_gen, 1);
}

unsigned long long agx_skip_total(void)
{
    unsigned long long t = 0;
    unsigned i;

    for (i = 1; i < AGX_SK_COUNT; i++)
        t += SK_LOAD(&g_cnt[i]);
    SK_LOCK(&g_lock);
    for (i = 0; i < g_ndyn; i++)
        t += g_dyn[i].n;
    t += g_other;
    SK_UNLOCK(&g_lock);
    return t;
}

unsigned long agx_skip_generation(void)
{
    return (unsigned long)SK_LOAD(&g_gen);
}

size_t agx_skip_format(char *buf, size_t cap, unsigned long pid)
{
    size_t len;
    unsigned i;
    int n;

    n = snprintf(buf, cap, "AGXSKIP v%d pid=%lu", AGX_SKIP_VERSION, pid);
    if (n < 0 || (size_t)n >= cap)
        return 0;
    len = (size_t)n;
    for (i = 1; i < AGX_SK_COUNT; i++) {
        unsigned long long v = SK_LOAD(&g_cnt[i]);

        if (!v)
            continue;
        n = snprintf(buf + len, cap - len, " %s=%llu", g_names[i], v);
        if (n < 0 || (size_t)n >= cap - len)
            return 0;
        len += (size_t)n;
    }
    SK_LOCK(&g_lock);
    for (i = 0; i < g_ndyn + 1u; i++) {
        unsigned long long v = i < g_ndyn ? g_dyn[i].n : g_other;

        if (!v)
            continue;
        n = snprintf(buf + len, cap - len, " %s=%llu", i < g_ndyn ? g_dyn[i].key : "other.dyn", v);
        if (n < 0 || (size_t)n >= cap - len) {
            SK_UNLOCK(&g_lock);
            return 0;
        }
        len += (size_t)n;
    }
    SK_UNLOCK(&g_lock);
    return len;
}

void agx_skip_reset(void)
{
    memset(g_cnt, 0, sizeof g_cnt);
    memset(g_dyn, 0, sizeof g_dyn);
    g_ndyn = 0;
    g_other = 0;
    g_gen = 0;
}

/* ================================================================================================================================================================================================
 * NATIVE-PERF S0: the UMD perf ledger (agxumd_ledger.h).  Kept in this file so that every host group that links the front already links it (no dependency beyond libc). */
#include "agxumd_ledger.h"

agx_ul g_agx_ul = { .on = -1 };

void agx_ul_add(unsigned ev, unsigned long long ticks, unsigned long long amount)
{
    if (ev >= AGX_ULE_N)
        return;
    SK_ADD(&g_agx_ul.ev[ev][0], 1u);
    SK_ADD(&g_agx_ul.ev[ev][1], ticks);
    SK_ADD(&g_agx_ul.ev[ev][2], amount);
    SK_ADD(&g_agx_ul.gen, 1u);
}

void agx_ul_flush(unsigned reason, const char *name, unsigned long long ops, unsigned long long passes)
{
    if (reason >= AGX_UL_REASONS)
        reason = AGX_UL_REASONS - 1u;
    if (!g_agx_ul.reason_name[reason])
        g_agx_ul.reason_name[reason] = name;                     /* a string literal: a racing second writer stores the same pointer value */
    SK_ADD(&g_agx_ul.reasons[reason], 1u);
    SK_ADD(&g_agx_ul.flush, 1u);
    SK_ADD(&g_agx_ul.ops, ops);
    SK_ADD(&g_agx_ul.passes, passes);
    SK_ADD(&g_agx_ul.gen, 1u);
}

void agx_ul_ecl(unsigned long long total, unsigned long long build, unsigned long long place, unsigned long long submit, unsigned long long wait,
                unsigned long long lock, unsigned long long locks, unsigned long long pool_bytes, unsigned long long subs, unsigned long long gap)
{
    SK_ADD(&g_agx_ul.ecl, total);
    SK_ADD(&g_agx_ul.build, build);
    SK_ADD(&g_agx_ul.place, place);
    SK_ADD(&g_agx_ul.submit, submit);
    SK_ADD(&g_agx_ul.wait, wait);
    SK_ADD(&g_agx_ul.lock, lock);
    SK_ADD(&g_agx_ul.locks, locks);
    SK_ADD(&g_agx_ul.pool_bytes, pool_bytes);
    SK_ADD(&g_agx_ul.subs, subs);
    SK_ADD(&g_agx_ul.gap, gap);
    SK_ADD(&g_agx_ul.gen, 1u);
}

int agx_ul_due(unsigned long long now, unsigned long long hz)
{
    const unsigned long long period = (hz ? hz : 1u) * AGX_UL_PERIOD_MS / 1000u;

    if (g_agx_ul.t_period != 0 && now - g_agx_ul.t_period < period)
        return 0;
    g_agx_ul.t_period = now ? now : 1u;
    return 1;
}

unsigned long long agx_ul_generation(void)
{
    return SK_LOAD(&g_agx_ul.gen);
}

typedef struct ulsb { char *b; size_t cap, n; int over; } ulsb;

static void ul_put(ulsb *s, const char *t)
{
    while (*t) {
        if (s->n + 1u < s->cap)
            s->b[s->n++] = *t;
        else
            s->over = 1;
        t++;
    }
}

static void ul_u(ulsb *s, unsigned long long v)
{
    char t[24];
    unsigned n = 0;

    do {
        t[n] = (char)('0' + v % 10u);
        v /= 10u;
        n++;
    } while (v && n < sizeof t);
    while (n) {
        char c[2] = { t[--n], 0 };

        ul_put(s, c);
    }
}

static unsigned long long ul_us(unsigned long long ticks, unsigned long long hz)
{
    return hz ? (ticks / hz) * 1000000ull + (ticks % hz) * 1000000ull / hz : ticks;
}

static void ul_kv(ulsb *s, const char *k, unsigned long long v)
{
    ul_put(s, " ");
    ul_put(s, k);
    ul_put(s, "=");
    ul_u(s, v);
}

static void ul_ev(ulsb *s, const char *k, unsigned ev, unsigned long long hz, int amount)
{
    ul_put(s, " ");
    ul_put(s, k);
    ul_put(s, "=");
    ul_u(s, SK_LOAD(&g_agx_ul.ev[ev][0]));
    ul_put(s, "/");
    ul_u(s, ul_us(SK_LOAD(&g_agx_ul.ev[ev][1]), hz));
    if (amount) {
        ul_put(s, "/");
        ul_u(s, SK_LOAD(&g_agx_ul.ev[ev][2]) >> 10);
    }
}

size_t agx_ul_format(char *buf, size_t cap, unsigned long pid, unsigned long long hz)
{
    ulsb s = { buf, cap, 0, 0 };
    const agx_ul *u = &g_agx_ul;

    if (!cap)
        return 0;
    ul_put(&s, "AGXPERF v1 pid=");
    ul_u(&s, pid);
    ul_kv(&s, "flush", SK_LOAD(&u->flush));
    ul_kv(&s, "ops", SK_LOAD(&u->ops));
    ul_kv(&s, "passes", SK_LOAD(&u->passes));
    ul_kv(&s, "ecl_us", ul_us(SK_LOAD(&u->ecl), hz));
    ul_kv(&s, "build_us", ul_us(SK_LOAD(&u->build), hz));
    ul_kv(&s, "place_us", ul_us(SK_LOAD(&u->place), hz));
    ul_kv(&s, "submit_us", ul_us(SK_LOAD(&u->submit), hz));
    ul_kv(&s, "wait_us", ul_us(SK_LOAD(&u->wait), hz));
    ul_kv(&s, "lock_us", ul_us(SK_LOAD(&u->lock), hz));
    ul_kv(&s, "locks", SK_LOAD(&u->locks));
    ul_kv(&s, "subs", SK_LOAD(&u->subs));
    ul_kv(&s, "poolkib", SK_LOAD(&u->pool_bytes) >> 10);
    ul_kv(&s, "gap_us", ul_us(SK_LOAD(&u->gap), hz));
    ul_ev(&s, "retw", AGX_ULE_RETWIDDLE, hz, 1);
    ul_ev(&s, "vpblt", AGX_ULE_VPBLT, hz, 1);
    ul_kv(&s, "vprefused", SK_LOAD(&u->ev[AGX_ULE_VPREFUSED][0]));
    ul_ev(&s, "cpucopy", AGX_ULE_CPUCOPY, hz, 0);
    ul_ev(&s, "maprd", AGX_ULE_MAPRD, hz, 0);
    ul_ev(&s, "mapwr", AGX_ULE_MAPWR, hz, 0);
    ul_ev(&s, "update", AGX_ULE_UPDATE, hz, 0);
    for (unsigned i = 0; i < AGX_UL_REASONS; i++) {
        const unsigned long long n = SK_LOAD(&u->reasons[i]);
        char k[32] = "fr.";
        const char *nm = u->reason_name[i];
        size_t j = 3;

        if (!n)
            continue;
        if (nm)
            for (; *nm && j + 1u < sizeof k; nm++)
                k[j++] = *nm;
        else {
            k[j++] = 'r';
            k[j++] = (char)('0' + i / 10u);
            k[j++] = (char)('0' + i % 10u);
        }
        k[j] = 0;
        ul_kv(&s, k, n);
    }
    if (s.over) {
        s.b[0] = 0;
        return 0;
    }
    s.b[s.n] = 0;
    return s.n;
}
