/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The EL2 side of the sampling profiler (el2_prof.h; OB_PROF=1 builds only). The ring is reserved by uefi_prepare in OpenBoot's heap below the
 * guest's window, like the stage-2 split pool: it takes no guest RAM, it is PROF_RING_MB MiB, and it stays reserved for the life of the image
 * (exit path: an image built without OB_PROF reserves nothing). Nothing here writes guest memory.
 */
#include "el2_prof.h"
#include "arm_cpu_regs.h"
#include "cpu_regs.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mbox.h"
#include "el2_guest.h"
#include "el2_stage2.h"
#include "errno.h"
#include "heap_holes.h"
#include "malloc.h"
#include "string.h"
#include "utils.h"

#ifndef PROF_RING_MB
#define PROF_RING_MB 8
#endif

struct el2_prof el2_prof;

/* Per vCPU, its own core only: the service deadline of the 10 ms work while profiling and the jitter generator. */
static struct {
    u64 due;
    u32 rng;
} prof_v[EL2_PROF_CPUS];

int el2_prof_reserve(u64 win_base)
{
    size_t bytes = (size_t)PROF_RING_MB << 20;
    volatile struct dbg_mbox *mb = dbg_main_mbox();
    void *p;

    if (el2_prof.ring && el2_s2_pool_fits(el2_prof.ring, el2_prof.ring_bytes, win_base, (u64)(uintptr_t)_base, (u64)(_end - _base)))
        goto publish;
    if (el2_prof.ring) { /* a window that moved over the old block: never sample into guest RAM */
        free((void *)(uintptr_t)el2_prof.ring);
        el2_prof.ring = el2_prof.ring_bytes = 0;
    }
    p = memalign(SZ_16K, bytes);
    if (!p || !el2_s2_pool_fits((u64)(uintptr_t)p, bytes, win_base, (u64)(uintptr_t)_base, (u64)(_end - _base)) ||
        heap_holes_skip((uintptr_t)p, bytes, SZ_16K) != (uintptr_t)p) {
        printf("el2: prof ring of %lu bytes at 0x%lx is not usable: launch refused\n", (u64)bytes, (u64)(uintptr_t)p);
        if (p)
            free(p);
        return -ENOMEM;
    }
    memset(p, 0, bytes);
    el2_prof.ring = (u64)(uintptr_t)p;
    el2_prof.ring_bytes = bytes;
    printf("el2: prof ring %lu MiB at 0x%lx, control at 0x%lx\n", (u64)(bytes >> 20), el2_prof.ring, (u64)(uintptr_t)&el2_prof);
publish:
    el2_prof.magic = EL2_PROF_MAGIC;
    if (mb) {
        __atomic_thread_fence(__ATOMIC_RELEASE);
        mb->el2_prof = (u64)(uintptr_t)&el2_prof;
    }
    return 0;
}

/* The word at va through the guest's stage 1, with the translation of the page it lies in cached in *page and *ipa (one AT per page). 0 when it does not translate. */
static u32 prof_word(u64 va, u64 *page, u64 *ipa)
{
    u64 pg = va & ~0xfffull;

    if (pg != *page) {
        *page = pg;
        *ipa = el2_guest_va_to_ipa(pg);
        if (*ipa && !el2_s2_in_dram(*ipa))
            *ipa = 0;
    }
    if (!*ipa)
        return 0;
    return *(const volatile u32 *)(uintptr_t)(*ipa + (va & 0xfff));
}

static void prof_sample(u32 idx, const struct el2_frame *f, u32 flags)
{
    struct el2_prof_cpu *c = &el2_prof.cpu[idx];
    u32 el = (f->spsr >> 4) & 1 ? ((f->spsr & 0xf) == 0 ? 0 : 1) : (u32)((f->spsr >> 2) & 3);
    u64 ttbr, slot_idx;
    s64 slot;
    struct el2_prof_rec *r;

    c->ticks++;
    if (el)
        c->el1++;
    else
        c->el0++;
    if (el && !(flags & EL2_PROF_F_ALL_EL))
        return;
    ttbr = mrs(TTBR0_EL12);
    if ((flags & EL2_PROF_F_TTBR) &&
        (ttbr & EL2_PROF_TTBR_BADDR) != (__atomic_load_n(&el2_prof.ttbr_match, __ATOMIC_RELAXED) & EL2_PROF_TTBR_BADDR)) {
        c->filtered++;
        return;
    }
    __atomic_fetch_add(&el2_prof.busy, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&el2_prof.armed, __ATOMIC_SEQ_CST))
        goto out;
    slot_idx = __atomic_fetch_add(&el2_prof.head, 1, __ATOMIC_RELAXED);
    slot = el2_prof_slot(slot_idx, el2_prof.cap);
    if (slot < 0)
        goto out;
    r = (struct el2_prof_rec *)(uintptr_t)(el2_prof.ring + (u64)slot * el2_prof.stride);
    r->pc = f->elr;
    r->lr = f->x[30];
    r->ttbr0 = ttbr;
    r->t = (u32)(mrs(CNTPCT_EL0) >> 8);
    r->vcpu = (u16)idx;
    r->el = (u8)el;
    r->flags = (f->spsr >> 4) & 1 ? EL2_PROF_RF_AARCH32 : 0;
    if ((flags & EL2_PROF_F_INSN) && el2_prof.stride >= EL2_PROF_REC_INSN) {
        u64 page = 1, ipa = 0; /* page 1: no page cached (a page base is 4 KiB aligned) */

        for (u32 i = 0; i < EL2_PROF_INSN_WORDS; i++) {
            u64 va = f->elr + 4 * (u64)i - 4 * EL2_PROF_INSN_FIRST;

            r->insn[i] = prof_word(va, &page, &ipa);
        }
        r->flags |= EL2_PROF_RF_INSN;
    }
    c->kept++;
    if (!c->tcr)
        c->tcr = mrs(TCR_EL12);
out:
    __atomic_fetch_sub(&el2_prof.busy, 1, __ATOMIC_RELEASE);
}

bool el2_prof_tick(u32 idx, const struct el2_frame *f, u64 cval, u64 now, u64 service, u64 *next)
{
    u32 flags, hz;
    u64 mask;

    if (idx >= EL2_PROF_CPUS || !__atomic_load_n(&el2_prof.armed, __ATOMIC_ACQUIRE)) {
        prof_v[idx < EL2_PROF_CPUS ? idx : 0].due = 0;
        *next = cval + service;
        return true;
    }
    mask = el2_prof.mask;
    hz = el2_prof.hz;
    flags = el2_prof.flags;
    if (!((mask >> idx) & 1) || hz < EL2_PROF_HZ_MIN || hz > EL2_PROF_HZ_MAX) {
        prof_v[idx].due = 0;
        *next = cval + service;
        return true;
    }
    if (!prof_v[idx].rng)
        prof_v[idx].rng = (u32)now ^ (idx * 0x9e3779b9u);
    prof_sample(idx, f, flags);
    return el2_prof_schedule(cval, now, el2_prof_period(mrs(CNTFRQ_EL0), hz, el2_prof_rand(&prof_v[idx].rng)), service, &prof_v[idx].due,
                             next);
}
