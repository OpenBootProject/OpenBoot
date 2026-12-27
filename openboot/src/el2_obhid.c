/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The obhid claim and the debug test-input registration (el2_obhid.h). Both run at EL2 on the guest vCPU that made the hypercall, after
 * the jump: they print nothing, allocate nothing, never wait in wfi; the claim touches only the input status page, the registration only
 * the mailbox word obhid_test (check_mtp_quiet.sh walks them from .text.el2_obhid_claim and .text.el2_obhid_test_hvc). */
#include "el2_obhid.h"
#include "edk2_usbpt.h"
#ifdef INPUT_SVC_TICK
#include "el2_input_svc.h"
#endif
#include "input_ring.h"
#include "mtfw_load.h"
#ifndef RELEASE
#include "dbg/dbg_mbox.h"
#include "dbg/dbg_region.h"
#include "el2_stage2.h"
#include "../../win/input/obhid/core/obhid_dbg_page.h" /* the one page definition (docs/obhid-debug.md section 3) */
#endif
#ifndef DBG_HOST
#include "arm_cpu_regs.h"
#include "utils.h"

u64 el2_obhid_clock(void)
{
    return mrs(CNTPCT_EL0);
}
#endif

static bool expired(u64 now, u64 deadline)
{
    return (s64)(now - deadline) >= 0;
}

/* HANDED, or FAULTED: a service core that faults is parked in wfe for good by input_vectors.S and never touches MTP again, so the claim
 * hands the device itself (compare-and-swap, so a later state is never overwritten). */
static bool handed(struct input_status *s)
{
    u32 st = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);

    if (st == INPUT_STATE_FAULTED)
        __atomic_compare_exchange_n(&s->state, &st, INPUT_STATE_HANDED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&s->state, __ATOMIC_ACQUIRE) == INPUT_STATE_HANDED;
}

/* SERVICED or STARTING: raise the claim (claim_req RAISED). STARTING (the core has not begun, so it has done no MTP round) becomes HANDED at once by
 * compare-and-swap; a core that starts later finds HANDED in el2_obhid_core_start and parks. Otherwise (SERVICED, or a core that won
 * the swap) wait for the host to take the claim between two of its rounds. */
static s64 claim_wait(struct input_status *s, u64 now_ticks, u64 tick_hz)
{
    u64 deadline = now_ticks + (u64)OBHID_CLAIM_SPIN_MS * tick_hz / 1000;
    u32 st = INPUT_STATE_STARTING;
    u8 exp;

    __atomic_store_n(&s->claim_req, OBHID_REQ_RAISED, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST); /* dmb ish: the raised claim is visible before the first state read */
    if (__atomic_compare_exchange_n(&s->state, &st, INPUT_STATE_HANDED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 0;
#ifdef INPUT_SVC_TICK
    /* no core polls: this vCPU takes the claim itself under the tick service's try-lock (input_svc_claim_inline), then waits for the HANDED
     * store of whoever took it (its own take stores it before the lock is let go) */
    {
        s64 rc = el2_input_svc_claim(s, (u64)OBHID_CLAIM_SPIN_MS * tick_hz / 1000);

        deadline = el2_obhid_clock() + (u64)OBHID_CLAIM_SPIN_MS * tick_hz / 1000;
        while (rc == 0 && !handed(s) && !expired(el2_obhid_clock(), deadline))
            ;
        return rc;
    }
#endif
    for (;;) {
        if (handed(s))
            return 0;
        if (expired(el2_obhid_clock(), deadline))
            break;
    }
    if (handed(s)) /* one last look: an answer at the deadline counts */
        return 0;
    /* Withdraw the request, so that a BUSY claim leaves the host servicing MTP as before: RAISED -> NONE by compare-and-swap. If the
     * host took it first (RAISED -> TAKEN, el2_obhid_claim_take) the swap loses: the host is between that swap and its HANDED store
     * (a barrier and one store), so the claim is made and waits for HANDED (or a fault, which hands the device as in handed()). */
    exp = OBHID_REQ_RAISED;
    if (__atomic_compare_exchange_n(&s->claim_req, &exp, OBHID_REQ_NONE, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return OBHID_CLAIM_BUSY;
    if (exp != OBHID_REQ_TAKEN) /* NONE: another claimant withdrew the shared request; no host took it, so none will hand over */
        return OBHID_CLAIM_BUSY;
    /* TAKEN: the host has committed (its HANDED store follows within a barrier). Bounded, in case it never arrives: the take is the
     * host's own swap, so the claim stands (0) and a faulted core is handed by handed(). */
    deadline = el2_obhid_clock() + (u64)OBHID_CLAIM_SPIN_MS * tick_hz / 1000;
    while (!handed(s) && !expired(el2_obhid_clock(), deadline))
        ;
    return 0;
}

/* The first claim call on a page records when it came and what it returned; later calls change neither. */
static void record_first(struct input_status *s, u64 now_ticks, u64 tick_hz, s64 rc)
{
    if (!__atomic_exchange_n(&s->claimed, 1, __ATOMIC_ACQ_REL)) {
        s->claim_ms = tick_hz >= 1000 ? (u32)(now_ticks / (tick_hz / 1000)) : 0;
        s->claim_rc = (s32)rc;
    }
}

s64 el2_obhid_claim(struct input_status *s, u64 now_ticks, u64 tick_hz)
{
    s64 rc;

    if (!s || s->magic != INPUT_STATUS_MAGIC)
        return OBHID_CLAIM_NO_MTP;
    switch (__atomic_load_n(&s->state, __ATOMIC_ACQUIRE)) {
        case INPUT_STATE_HANDED:
            rc = 0;
            break;
        case INPUT_STATE_SERVICED:
        case INPUT_STATE_STARTING: /* the handover stopped waiting for the core, which may still start (claim_wait) */
            rc = claim_wait(s, now_ticks, tick_hz);
            break;
        default: /* OFF, SETTLING, UNSERVICED, FAULTED: nothing services MTP */
            __atomic_store_n(&s->state, INPUT_STATE_HANDED, __ATOMIC_RELEASE);
            rc = 0;
            break;
    }
    record_first(s, now_ticks, tick_hz, rc);
    return rc;
}

/* Written once before the guest runs (uefi_launch), read by the claim on a guest vCPU after the jump. */
static u32 g_rec_flags;
static u32 g_board_flags; /* set once at boot, before any guest runs */

u32 el2_obhid_mtp_flags(const struct mtp_snapshot *m, bool debug_link)
{
    return edk2_usbpt_mtp_flags(m->kbd_ready, mtfw_tp_loaded_flag(m->load), debug_link);
}

bool el2_obhid_mtp_records(const struct mtp_snapshot *m, bool debug_link, u32 *flags)
{
    bool go = input_mtp_up(m);

    *flags = go ? el2_obhid_mtp_flags(m, debug_link) : 0;
    return go;
}

void el2_obhid_set_board_flags(u32 flags)
{
    g_board_flags = flags;
}

void el2_obhid_set_rec_flags(u32 flags)
{
    __atomic_store_n(&g_rec_flags, flags, __ATOMIC_RELEASE);
}

/* C8-S1: a claim is admitted only when the record the guest got says KBD_READY (el2_obhid_mtp_records produced it). Without it nothing
 * is raised and the state is untouched, so the service host (the dedicated core or the tick-hosted run) goes on servicing MTP and the
 * virtual keyboard; the refusal is recorded like any first claim (the monitor's `input` shows claim -5). */
void el2_obhid_claim_regs(struct input_status *s, u64 now_ticks, u64 tick_hz, u64 *x0, u64 *x1)
{
    u32 flags = __atomic_load_n(&g_rec_flags, __ATOMIC_ACQUIRE);
    s64 rc;

    if (!s || s->magic != INPUT_STATUS_MAGIC) {
        rc = OBHID_CLAIM_NO_MTP;
    } else if (!(flags & OPENBOOT_USBPT_MTP_KBD_READY)) {
        rc = OBHID_CLAIM_NOT_READY;
        record_first(s, now_ticks, tick_hz, rc);
    } else {
        rc = el2_obhid_claim(s, now_ticks, tick_hz);
    }
    *x0 = (u64)rc;
    *x1 = rc == 0 ? flags | g_board_flags : 0;
}

#ifndef RELEASE
/* ---- the debug test-input registration (docs/obhid-debug.md section 2) ---- */

#define TEST_PAGE ((u64)sizeof(struct obhid_dbg_page))
_Static_assert(sizeof(struct obhid_dbg_page) == 4096, "the registration takes exactly one 4 KiB page");

/* [a, a + TEST_PAGE) and [b, b + len) share a byte. The page's end does not wrap (checked by the caller); the range's end may, so it is
 * compared as a length: a page above b overlaps when a - b < len. */
static bool page_overlaps(u64 a, u64 b, u64 len)
{
    if (!len)
        return false;
    return a >= b ? a - b < len : b - a < TEST_PAGE;
}

/* The page lies in guest-usable DRAM and in none of EL2's own memory. */
static bool test_page_ok(const volatile struct dbg_mbox *mb, u64 pa)
{
    u64 last = pa + TEST_PAGE - 1;

    if (last < pa || !el2_s2_in_dram(pa) || !el2_s2_in_dram(last))
        return false;
    return !page_overlaps(pa, mb->cfg.image_base, mb->cfg.image_size) && !page_overlaps(pa, mb->cfg.heap_base, mb->cfg.heap_size) &&
           !page_overlaps(pa, DBG_REGION_BASE, DBG_REGION_SIZE);
}

s64 el2_obhid_test_hvc(volatile struct dbg_mbox *mb, u64 x1, u64 x2, u64 x3)
{
    if (!x1) {
        if (mb)
            __atomic_store_n(&mb->obhid_test, 0, __ATOMIC_RELEASE);
        return 0;
    }
    if (!dbg_mbox_core_up(mb) || !__atomic_load_n(&mb->host_attached, __ATOMIC_ACQUIRE))
        return OBHID_TEST_NOT_ATTACHED;
    if ((x1 & (TEST_PAGE - 1)) || x2 != TEST_PAGE || x3 != OBHID_DBG_VERSION || !test_page_ok(mb, x1))
        return OBHID_TEST_INVALID;
    __atomic_store_n(&mb->obhid_test, x1, __ATOMIC_RELEASE);
    return 0;
}
#endif
