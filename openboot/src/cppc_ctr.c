/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Stage-2 CPPC reference and delivered counters; see cppc_ctr.h. Shim reason: Windows has no Apple DVFS or SMC
 * driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native Windows driver.
 *
 * Seqlock: every field a reader looks at is read and written with __atomic builtins. Writer: lock (acquire CAS),
 * seq odd (relaxed), a full fence (odd seq before the data stores and the clock's memory accesses; not before a
 * CNTPCT read: cppc_ctr.h gives the AArch64 recipe), relaxed data stores, seq even (release), unlock (release).
 * Reader: seq (acquire), relaxed data loads, acquire fence, seq again; the snapshot is used only when both seq
 * loads are equal and even. */
#include "cppc_ctr.h"

static struct cppc_vctr *vctr(struct cppc_ctrs *c, u8 cpu)
{
    if (!c || cpu >= c->n || cpu >= CPPC_MAX_CPUS)
        return NULL;
    return &c->v[cpu];
}

/* count + rem/1000 advanced by dt_ns * mhz / 1000, exactly; dt is split into us and a ns rest so the product
 * stays within 64 bits (us * 4608 overflows after about 127 years). */
static void advance(u64 *count, u32 *rem, u64 dt_ns, u32 mhz)
{
    u64 x = (dt_ns % 1000u) * mhz + *rem; /* < 1000 * 2^32 + 1000 */
    *count += (dt_ns / 1000u) * mhz + x / 1000u;
    *rem = (u32)(x % 1000u);
}

void cppc_ctr_init(struct cppc_ctrs *c, u8 n, const u32 *nominal_mhz, const u32 *f_mhz, u64 now_ns)
{
    if (!c)
        return;
    u8 *p = (u8 *)c; /* byte-wise, padding included */
    for (u32 i = 0; i < sizeof(*c); i++)
        p[i] = 0;
    c->n = n > CPPC_MAX_CPUS ? (u8)CPPC_MAX_CPUS : n;
    for (u32 i = 0; i < c->n; i++) {
        struct cppc_vctr *v = &c->v[i];
        v->last_ns = now_ns;
        v->nominal_mhz = nominal_mhz ? nominal_mhz[i] : 0;
        v->f_mhz = f_mhz ? f_mhz[i] : 0;
        v->running = true;
    }
}

void cppc_ctr_set_clock(struct cppc_ctrs *c, u64 (*clock_ns)(void))
{
    if (c)
        __atomic_store_n(&c->clock, clock_ns, __ATOMIC_RELEASE);
}

/* Takes the lock, makes seq odd and returns the writer's time (the clock function's, when one is installed). */
static u64 begin(struct cppc_ctrs *c, struct cppc_vctr *v, u64 now_ns)
{
    u32 unlocked = 0;
    while (!__atomic_compare_exchange_n(&v->lock, &unlocked, 1u, true, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        unlocked = 0;
    u32 s = __atomic_load_n(&v->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&v->seq, s + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    u64 (*clock_ns)(void) = __atomic_load_n(&c->clock, __ATOMIC_ACQUIRE);
    return clock_ns ? clock_ns() : now_ns;
}

static void end(struct cppc_vctr *v)
{
    u32 s = __atomic_load_n(&v->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&v->seq, s + 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&v->lock, 0u, __ATOMIC_RELEASE);
}

/* Inside the critical section: counts up to t while running; last_ns never moves backwards. */
static void fold(struct cppc_vctr *v, u64 t)
{
    u64 last = __atomic_load_n(&v->last_ns, __ATOMIC_RELAXED);
    if (t <= last)
        return;
    if (__atomic_load_n(&v->running, __ATOMIC_RELAXED)) {
        u64 ref = __atomic_load_n(&v->ref, __ATOMIC_RELAXED), del = __atomic_load_n(&v->del, __ATOMIC_RELAXED);
        u32 rr = __atomic_load_n(&v->ref_rem, __ATOMIC_RELAXED), dr = __atomic_load_n(&v->del_rem, __ATOMIC_RELAXED);
        advance(&ref, &rr, t - last, __atomic_load_n(&v->nominal_mhz, __ATOMIC_RELAXED));
        advance(&del, &dr, t - last, __atomic_load_n(&v->f_mhz, __ATOMIC_RELAXED));
        __atomic_store_n(&v->ref, ref, __ATOMIC_RELAXED);
        __atomic_store_n(&v->del, del, __ATOMIC_RELAXED);
        __atomic_store_n(&v->ref_rem, rr, __ATOMIC_RELAXED);
        __atomic_store_n(&v->del_rem, dr, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&v->last_ns, t, __ATOMIC_RELAXED);
}

void cppc_ctr_wfi_enter(struct cppc_ctrs *c, u8 cpu, u64 now_ns)
{
    struct cppc_vctr *v = vctr(c, cpu);
    if (!v)
        return;
    fold(v, begin(c, v, now_ns));
    __atomic_store_n(&v->running, false, __ATOMIC_RELAXED);
    end(v);
}

void cppc_ctr_wfi_exit(struct cppc_ctrs *c, u8 cpu, u64 now_ns)
{
    struct cppc_vctr *v = vctr(c, cpu);
    if (!v)
        return;
    fold(v, begin(c, v, now_ns)); /* not running: only last_ns moves, the WFI time is not counted */
    __atomic_store_n(&v->running, true, __ATOMIC_RELAXED);
    end(v);
}

void cppc_ctr_set_freq(struct cppc_ctrs *c, u8 cpu, u32 f_mhz, u64 now_ns)
{
    struct cppc_vctr *v = vctr(c, cpu);
    if (!v)
        return;
    fold(v, begin(c, v, now_ns)); /* the time up to the change counts at the old frequency */
    __atomic_store_n(&v->f_mhz, f_mhz, __ATOMIC_RELAXED);
    end(v);
}

bool cppc_ctr_read(const struct cppc_ctrs *c, u8 cpu, u64 now_ns, u64 *ref, u64 *del)
{
    if (!c || !ref || !del || cpu >= c->n || cpu >= CPPC_MAX_CPUS)
        return false;
    const struct cppc_vctr *v = &c->v[cpu];
    for (u32 try = 0; try < CPPC_CTR_READ_TRIES; try++) {
        u32 s1 = __atomic_load_n(&v->seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u)
            continue; /* a writer is inside */
        u64 last = __atomic_load_n(&v->last_ns, __ATOMIC_RELAXED);
        u64 r = __atomic_load_n(&v->ref, __ATOMIC_RELAXED), d = __atomic_load_n(&v->del, __ATOMIC_RELAXED);
        u32 rr = __atomic_load_n(&v->ref_rem, __ATOMIC_RELAXED), dr = __atomic_load_n(&v->del_rem, __ATOMIC_RELAXED);
        u32 nom = __atomic_load_n(&v->nominal_mhz, __ATOMIC_RELAXED), f = __atomic_load_n(&v->f_mhz, __ATOMIC_RELAXED);
        bool run = __atomic_load_n(&v->running, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&v->seq, __ATOMIC_RELAXED) != s1)
            continue;
        if (run && now_ns > last) {
            advance(&r, &rr, now_ns - last, nom);
            advance(&d, &dr, now_ns - last, f);
        }
        *ref = r;
        *del = d;
        return true;
    }
    return false;
}
