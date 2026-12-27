/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The obhid claim (EL2_HVC_FID_OBHID_CLAIM): Windows' obhid.sys takes the built-in keyboard/trackpad (MTP mailbox and DockChannel)
 * over from EL2. After a successful claim no EL2 code services MTP again: no mailbox, no DockChannel FIFO, no command ring.
 *
 * Two service hosts exist, and the claim is correct with either. Both make the same one check, el2_obhid_claim_take, before every MTP
 * round, from inside their own exclusion:
 *   - INPUT_SVC=core (this tree's only mode): the dedicated service core (input_loop.c, input_core_main) checks at the top of each round;
 *     a taken claim parks it in wait_wfi for good (the USBPT PHY-kick poll, which is not MTP, still runs between its waits).
 *   - INPUT_SVC=tick (a development stream 8774620, not in this tree): the vCPU-tick service run must make the same check at
 *     the top of its MTP round, under its trylock (svc_round in el2_input_svc.c:19: `if (el2_obhid_claim_take(s)) return 0;` before
 *     ui_mtp_service). A taken claim then only stops the MTP round; the run's PHY-kick poll and accounting go on. The line is added
 *     when that branch meets this one; check_mtp_quiet.sh fails a tree whose el2_input_svc.c lacks it. Without it a claim in a tick
 *     image returns OBHID_CLAIM_BUSY (nobody writes HANDED), so the omission is loud, never a shared device.
 * The claimant cannot tell the hosts apart and does not need to: it raises claim_req (RAISED) and waits for the host to write HANDED,
 * which the host does only between two rounds, so HANDED means that no MTP access of EL2 is in flight and none follows. If the host
 * does not answer in time the claimant withdraws the request (RAISED -> NONE by compare-and-swap) and returns OBHID_CLAIM_BUSY: the
 * state is unchanged and the host keeps servicing MTP; a later claim raises the request again. A host that took the request first
 * (RAISED -> TAKEN) wins that race: the claimant then waits (bounded) for its HANDED. claim_req is ONE request shared by every
 * claimant: if the withdrawal swap loses and reads NONE, another claimant withdrew it, no host took anything, and this claimant also
 * returns OBHID_CLAIM_BUSY (it never waits for a HANDED that nobody will write). So BUSY always means "EL2 still services MTP". The one exception is
 * a dedicated core that was started but has not begun (STARTING): the claim hands the device itself by compare-and-swap, and the core,
 * whose start is the matching compare-and-swap (el2_obhid_core_start), parks before its first round.
 */

#ifndef EL2_OBHID_H
#define EL2_OBHID_H
#include "release_gate.h" /* `#ifndef RELEASE` below, and in el2_obhid.c, which gets RELEASE through this header */
#include "input_status.h"
#include "types.h"

#define OBHID_CLAIM_SPIN_MS 5    /* how long the claim waits for the service host to answer, counter time */
#define OBHID_CLAIM_NO_MTP  (-1) /* no input status page: MTP was never brought up */
#define OBHID_CLAIM_BUSY    (-3) /* the service host did not answer in OBHID_CLAIM_SPIN_MS; the request was withdrawn, EL2 still services MTP */
/* C8-S1: the stored record Flags lack KBD_READY (no record was produced, so the settle did not bring the keyboard up): nothing is raised,
 * EL2 keeps servicing MTP and with it the virtual keyboard. Distinct from every other code of the two obhid hypercalls (-1 to -4). */
#define OBHID_CLAIM_NOT_READY (-5)

/* claim_req: 0 none, 1 raised by the claimant, 2 taken by the host (written only by el2_obhid_claim_take, then HANDED follows). */
#define OBHID_REQ_NONE   0
#define OBHID_REQ_RAISED 1
#define OBHID_REQ_TAKEN  2

/* The counter (CNTPCT_EL0 at EL2; the host tests define their own, a fake clock that also runs a fake service host). */
u64 el2_obhid_clock(void);

/*
 * The claim hypercall's work, on the guest vCPU that made the call. now_ticks is the counter at the call, tick_hz its frequency.
 *   SERVICED (a host services MTP): raise claim_req, then spin reading the state for at most OBHID_CLAIM_SPIN_MS of counter time (no
 *     wfi, no print, no allocation): 0 once it is HANDED, else withdraw the request and return OBHID_CLAIM_BUSY (state unchanged; if
 *     the host took the request meanwhile the withdrawal loses (reads TAKEN) and the claim waits for HANDED, 0; if another claimant
 *     withdrew it (reads NONE) the claim returns BUSY too). A FAULTED core seen in the spin is parked for good
 *     (input_vectors.S), so the claim hands the device itself.
 *   STARTING (input_handover stopped waiting for a core that may still start, input_core.c): raise claim_req, then STARTING -> HANDED
 *     by compare-and-swap, 0; a core that starts later parks in el2_obhid_core_start. A core that won the swap is SERVICED: as above.
 *   OFF, SETTLING, UNSERVICED, FAULTED (nothing services MTP): the state becomes HANDED, 0.
 *   HANDED: 0.
 *   No page (NULL or a bad magic): OBHID_CLAIM_NO_MTP, nothing recorded.
 * The first call on a page records claim_ms (counter ms at the call) and claim_rc; later calls change neither.
 */
s64 el2_obhid_claim(struct input_status *s, u64 now_ticks, u64 tick_hz);

/*
 * The record Flags (P:T13). The producer builds the Kind 1 Port 0 record once, before the jump, from the settle's snapshot
 * (el2_obhid_mtp_flags); uefi_launch.c stores that value here, after the handoff holding the record was built. The claim hypercall
 * returns it in x1, so obhid's rec_flags (KBD_READY, TP_LOADED, DEBUG_LINK) can only come from the record the guest also reads in its
 * ACPI table. Nothing stored (no record produced) reads as 0, and the claim hypercall refuses a claim without KBD_READY (C8-S1).
 */
struct mtp_snapshot;
/* TP_LOADED is mtfw_tp_loaded_flag(m->load) of mtfw_load.h (owner binding 1): the record says "trackpad firmware loaded" only for the
 * load verdict INPUT_LOAD_OK, the one the console line "mtfw: load ok" reports. */
u32 el2_obhid_mtp_flags(const struct mtp_snapshot *m, bool debug_link);
/* C8-S1 (final-review-4 S1): whether the guest gets the MTP records at all. True only when the settle brought the keyboard up
 * (input_mtp_up: D_RUN, RTKit boot complete, keyboard ready); then *flags = el2_obhid_mtp_flags(m, debug_link), which holds KBD_READY.
 * Else false and *flags = 0: no MTP0 node, so no obhid, and EL2 keeps the keyboard (the virtual one), as before obhid existed. The
 * trackpad load verdict does not take part: the load and its "mtfw: load ok" line happen in the settle whatever this returns. */
bool el2_obhid_mtp_records(const struct mtp_snapshot *m, bool debug_link, u32 *flags);
void el2_obhid_set_rec_flags(u32 flags);
/* Board facts for obhid (OBHID_CLAIM_F_*, obhid_touch5a.h), added to x1 of a successful claim only: the UEFI firmware refuses a record
 * with flag bits it does not know. 0 on every board but the ones main.c names. */
void el2_obhid_set_board_flags(u32 flags);
/* The hypercall's registers: no page, OBHID_CLAIM_NO_MTP; stored record flags without KBD_READY (no record produced, C8-S1),
 * OBHID_CLAIM_NOT_READY with nothing raised and the state untouched (recorded as a first call); else el2_obhid_claim. *x0 = (u64)rc,
 * *x1 = the stored record flags and the board flags when rc == 0, else 0. */
void el2_obhid_claim_regs(struct input_status *s, u64 now_ticks, u64 tick_hz, u64 *x0, u64 *x1);

/*
 * The debug test-input registration (EL2_HVC_FID_OBHID_TEST, docs/obhid-debug.md section 2; P:T16). A debug obhid.sys registers its
 * shared page (struct obhid_dbg_page of win/input/obhid/core/obhid_dbg_page.h) so that the debug core's `monitor input inject` writes there.
 *   x1 = 0: unregister (obhid_test = 0), 0, whatever x2, x3 and the session are (also when nothing was registered, or mb is NULL).
 *   no debug core up (dbg_mbox_core_up) or host_attached 0: OBHID_TEST_NOT_ATTACHED, nothing changed.
 *   x1 not 4096-aligned, x2 != 4096, x3 != OBHID_DBG_VERSION (2), the page not inside [EL2_S2_DRAM_BASE, EL2_S2_DRAM_END) on both ends,
 *   or overlapping OpenBoot's image, heap (mb->cfg) or the debug region (DBG_REGION_BASE/SIZE): OBHID_TEST_INVALID, nothing changed.
 *   else: one aligned 8-byte store of x1 into mb->obhid_test, 0.
 * Checks in that order (docs/obhid-debug.md 2). Runs on a guest vCPU after the jump: no print, no allocation, no lock, no wfi
 * (check_mtp_quiet.sh walks .text.el2_obhid_test_hvc). Stage 2 is not touched: guest RAM is mapped identity (INFERRED, docs 8).
 * Not in a RELEASE build: there the FID is UNKNOWN (el2_hvc_classify) and answers NOT_SUPPORTED (-1).
 */
#define OBHID_TEST_INVALID      (-2) /* INVALID_PARAMETERS */
#define OBHID_TEST_NOT_ATTACHED (-4) /* no debug core up or no session attached (-3 is the claim's BUSY, unused here) */
#ifndef RELEASE
struct dbg_mbox;
s64 el2_obhid_test_hvc(volatile struct dbg_mbox *mb, u64 x1, u64 x2, u64 x3);
#endif

/* Before HANDED becomes visible every earlier access of the host (MMIO of the mailbox and DockChannel included) has completed. */
#ifdef DBG_HOST
#define EL2_OBHID_HANDED_BARRIER() __atomic_thread_fence(__ATOMIC_SEQ_CST)
/* Host tests only: a hook between the take's load and its compare-and-swap (a test sets claim_req there, as a withdrawing claimant
 * would). A weak null definition in every translation unit; a test defines the real one. Empty in the target build. */
__attribute__((weak)) void (*el2_obhid_take_hook)(struct input_status *s);
#define EL2_OBHID_TAKE_POINT(s)           \
    do {                                  \
        if (el2_obhid_take_hook)          \
            el2_obhid_take_hook(s);       \
    } while (0)
#else
#define EL2_OBHID_HANDED_BARRIER() __asm__ volatile("dsb sy" ::: "memory")
#define EL2_OBHID_TAKE_POINT(s)           \
    do {                                  \
    } while (0)
#endif

/*
 * The service host's check, before each MTP round and inside the host's own exclusion (only one host round runs at a time). false: no
 * claim, service as before. true: a claim was taken (claim_req RAISED -> TAKEN by compare-and-swap, so a withdrawing claimant and the
 * host cannot both win); the state is HANDED (written here once, after the barrier) and the caller must not touch MTP again. One
 * acquire load when there is no claim.
 */
static inline bool el2_obhid_claim_take(struct input_status *s)
{
    u8 req = __atomic_load_n(&s->claim_req, __ATOMIC_ACQUIRE);

    if (req == OBHID_REQ_NONE)
        return false;
    if (req == OBHID_REQ_RAISED) {
        EL2_OBHID_TAKE_POINT(s);
        if (!__atomic_compare_exchange_n(&s->claim_req, &req, OBHID_REQ_TAKEN, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return req == OBHID_REQ_TAKEN; /* the claimant withdrew first (NONE): no claim */
        EL2_OBHID_HANDED_BARRIER();
        __atomic_store_n(&s->state, INPUT_STATE_HANDED, __ATOMIC_RELEASE);
    }
    return true;
}

/*
 * The dedicated service core's start (input_core_main), in place of its plain `state = SERVICED`: STARTING becomes SERVICED by
 * compare-and-swap, so a claim that handed the device while the core had not started yet (el2_obhid_claim's STARTING case) is not
 * overwritten. false: the state is HANDED, the core parks before its first round. Any other state is overwritten with SERVICED, as the
 * plain store did.
 */
static inline bool el2_obhid_core_start(struct input_status *s)
{
    u32 st = INPUT_STATE_STARTING;

    if (__atomic_compare_exchange_n(&s->state, &st, INPUT_STATE_SERVICED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return true;
    if (st == INPUT_STATE_HANDED)
        return false;
    __atomic_store_n(&s->state, INPUT_STATE_SERVICED, __ATOMIC_RELEASE);
    return true;
}

#endif
