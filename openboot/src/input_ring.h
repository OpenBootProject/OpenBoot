/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pure logic of the built-in input service: report capture into the status rings, the settle verdict,
 * the input-core pick and the blob verdict. No MMIO, no globals. */

#ifndef INPUT_RING_H
#define INPUT_RING_H

#include "types.h"
#include "input_status.h"

#define INPUT_SETTLE_MS 30000
#define INPUT_POLL_US 500
#define INPUT_IDLE_TRIALS 8     /* poll rounds with a wfi wait before the idle mode is chosen */
#define INPUT_IDLE_LATE_US 2000 /* a wait that lasted longer than this was woken late: the core spins instead */
#define INPUT_HANDOVER_MS 100   /* how long the main core waits for the input core to take the call */

enum { INPUT_SETTLE_WAIT, INPUT_SETTLE_DONE, INPUT_SETTLE_FAIL };
enum { INPUT_COPY_OK, INPUT_COPY_BUSY, INPUT_COPY_GONE };

struct mtp_snapshot {
    u8 dstate, tp, kbd_ready, booted;
    u32 load;
};

/* The settle's "up": the driver runs (D_RUN), RTKit finished its boot (booted 2) and the keyboard is ready. input_settle_verdict ends the
 * settle early only on it; the guest gets MTP records only on it (el2_obhid_mtp_records, C8-S1). */
static inline bool input_mtp_up(const struct mtp_snapshot *m)
{
    return m->dstate == MTP_D_RUN && m->booted == 2 && m->kbd_ready;
}

void input_status_init(struct input_status *s, u32 mtfw, u32 mtfw_len, u32 mtfw_crc32);
/* Returns INPUT_RING_NONE, _KEY or _TOUCH. Besides the rings it keeps the evidence of input_ext: per-interface counts, the
 * log of frames no ring stores, the distinct key reports, key and touch statistics, extreme-frame snapshots and the
 * touch transition log. It sends nothing and calls nothing but memcpy/memset. */
u32 input_capture(struct input_status *s, u32 iface, const u8 *payload, u32 size, u32 t_ms);
u32 mtfw_verdict(const u8 *blob, u32 len, u32 want_crc32);
u32 input_settle_verdict(const struct mtp_snapshot *m, u32 elapsed_ms, u32 limit_ms);
/* The settle wait of input_settle over ops (the host tests drive it with a fake clock). Each pass: poll (one driver tick and the snapshot after it,
 * returns the clock in ms), service, the verdict, and pause (1 ms) unless it is over. service is what the boot core owes a coprocessor whose usual
 * servicer, the guest's EL2 tick, does not run yet (the vANS controller's ANS, brought up early); it may be NULL. Returns the ms from t0 of the last pass. */
struct input_settle_ops {
    void *ctx;
    u32 (*poll)(void *ctx, struct mtp_snapshot *m);
    void (*service)(void *ctx);
    void (*pause)(void *ctx);
};
u32 input_settle_loop(const struct input_settle_ops *ops, u32 t0, u32 limit_ms);
int input_pick_cpu(int ncpus, int boot_idx, int dbg_idx, const bool *alive);
/* INPUT_SVC=tick, the launch helper (input_loop.c): the last guest core serves the EL2 work from input_handover until the guest's CPU_ON for it. posted_func is
 * the function in its spin-table slot (its own entry, input_core_main, while nothing else was posted), vcpu_boot_func the address of el2_vcpu_boot, which
 * smp_post puts there on CPU_ON. HELPER_BECOME_VCPU only for a posted el2_vcpu_boot; any other value, 0 included, keeps the helper working. */
enum helper_act { HELPER_WORK, HELPER_BECOME_VCPU };
enum helper_act helper_next(u64 posted_func, u64 vcpu_boot_func);
u32 input_cmd_poll(struct input_status *s);
/* One key-ring slot (index idx) copied the way input_rec_stable says (seq, acquire barrier, copy, acquire barrier, seq): OK, BUSY while
 * the writer rewrites it (seq 0), GONE when it holds a later index than idx. */
u32 input_key_copy(const struct input_key_rec *slot, u64 idx, struct input_key_rec *out);
/* INPUT_IDLE_WFI when the longest wait of the trial rounds ended within INPUT_IDLE_LATE_US, else INPUT_IDLE_SPIN. */
u32 input_idle_verdict(u64 max_gap_ticks, u64 cntfrq);
/* One service round into the core block of the page: one more call, its ticks, and the maxima of the round's service ticks,
 * of the wait before it (gap_ticks) and of the wakes that wait took. Plain stores of aligned words: the core block is not
 * covered by stats_seq, the reader takes each field with a single load. */
void input_svc_account(struct input_core_stats *c, u64 svc_ticks, u64 gap_ticks, u32 wakes);
/* The quiet fault vectors' writer: ESR, ELR and FAR of the fault, a barrier, the count, the state FAULTED, a barrier. A leaf that uses no
 * stack (check_mtp_quiet.sh checks the built object): the vectors may run on a bad stack. */
void input_fault_record(struct input_status *s, u64 esr, u64 elr, u64 far);

#endif
