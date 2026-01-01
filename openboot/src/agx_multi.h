// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx_multi.h: the pure parts of the `agxfw render 20 <test>` family (task F item 2, built with AGX_MULTI=1): several contexts and jobs at once.
 * Verdict lines, the leak-check line (the format of task E's `agxfw stop: leak check` line, see below), the submit-order record, the event-6 owner pick, the list of what a render boot
 * lacks for a compute job. No hardware access, no allocation, no log output: host-testable (tests/agx_el2_host). */
#ifndef AGX_MULTI_H
#define AGX_MULTI_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

/* the EL2 image has no libc formatter: the caller hands in its own (agx_el2_io.vfmt); the host tests pass vsnprintf. Without one every formatter writes an empty string. */
typedef int (*agx_mu_vfmt_fn)(char *buf, size_t size, const char *fmt, va_list ap);
void agx_mu_set_fmt(agx_mu_vfmt_fn f);

enum agx_mu_test { AGX_MU_A = 1, AGX_MU_B = 2, AGX_MU_C = 3, AGX_MU_D = 4, AGX_MU_E = 5 };
enum agx_mu_state { AGX_MU_PASS, AGX_MU_FAIL, AGX_MU_REFUSED };

/* `agxfw render 20 <arg>`: bits 7:0 = test (1 a .. 4 d), then per test: a: bits 15:8 set id of context A, 23:16 set id of context B (render 11 ids); c: bits 15:8 rounds (0 = 20),
 * bit 16 = keep the memory of a destroyed context (no pool rewind: the leak line then shows the growth on purpose), bits 31:24 = kernel index (0 = 240); b: bits 15:8 = kernel index (0 = 240);
 * d: bits 15:8 = kernel index (0 = 240), bits 23:16 = delay after the doorbell before the record is removed, in 100 us units (0 = 1000 us). */
/* test a, further bits: bit 24 = SEQUENTIAL (kick A, wait for A's stamps or the timeout, A's verdict, only then kick B, wait, verdict; per set the partial-render counters);
 * bit 25 = WIDE ids: the set ids are 16 bits wide at bits 47:32 (A) and 63:48 (B) and bits 23:8 must be zero (ids >= 256, e.g. 343); bit 26 = RECOVER (both jobs kicked back to back as in the plain form, then, when A has
 * stamped and left partial renders (S1 +0x70 non-zero), the level-1 recovery runs for A while B may still be in flight (K4: not bit 24 together with bit 26). Every other bit of test a is reserved: reserved = 1, the monitor refuses. */
/* test e: the pieces of a sequential experiment as separate commands, so that the operator's command list says which job runs where and when each instance is registered with
 * the firmware. Bits 7:0 = 5, bits 11:8 = op (1 SETUP, 2 RESTAGE, 3 RUN), bits 13:12 = slot (0 / 1), then per op:
 *   SETUP   (one render instance in slot k): bits 19:16 context 1..8 (AGX_FWBOOT_UCTX_N), bit 20 = NO staging (buffers and channels only; the set follows by RESTAGE), bits 47:32 set id (0 only with bit 20);
 *   RESTAGE (stage a set into the slot's instance: `render 11 <id>; render 9 1` on it; a slot that already has a replay gets it replaced in place): bits 47:32 set id, bit 21 = ADOPT the other slot's staging arena
 *           (same context: the mappings at the captured VAs are the context's, two sets cannot be mapped twice; needs the other slot set up and staged, and this one not staged);
 *   RUN     (prepare, kick, wait, verdict of the slot's instance): bits 27:24 = idle gap in seconds before the kick (0..15; the rings are served meanwhile).
 * Every other bit is reserved: reserved = 1, the monitor refuses. */
enum agx_mu_eop { AGX_MU_E_SETUP = 1, AGX_MU_E_RESTAGE = 2, AGX_MU_E_RUN = 3 };
struct agx_mu_arg {
    unsigned test;
    int sequential, wide, reserved;
    int recover;                  /* test a, bit 26 (K4 of the fourth driver-night list): back to back, then the level-1 recovery for A's partial renders while B may still be in flight */
    unsigned set_a, set_b;
    unsigned rounds;
    int keep_mem;
    unsigned kern, delay_us;
    /* test e */
    unsigned e_op, e_slot, e_ctx, e_set, e_gap_s;
    int e_nostage, e_adopt;
};
#define AGX_MU_ROUNDS_DEFAULT 20u
#define AGX_MU_ROUNDS_MAX 64u
#define AGX_MU_NCTX 8u       /* contexts of test c */
#define AGX_MU_KERN_DEFAULT 240u /* the health-check kernel, built into every image (agx_fwboot.c AGX_WAKE_RESET_KERN_FALLBACK) */
void agx_mu_arg_decode(uint64_t arg, struct agx_mu_arg *out);
const char *agx_mu_test_name(unsigned test); /* "a".."e", "?" */

/* "agxfw multi <test>: PASS|FAIL|REFUSED: <reason>" (the ONE final line of every test) */
int agx_mu_verdict_line(char *out, size_t cap, unsigned test, enum agx_mu_state st, const char *reason);

/* the leak check of a round is the one of task E: struct agx_stop_leak / agx_leak_line / agx_leak_clean / agx_leak_same (agx_restart.h), prefix "agxfw multi destroy: " */

/* submit order: the order in which the doorbells of the jobs were rung (index of the job per doorbell) */
struct agx_mu_order {
    unsigned n;
    uint8_t seq[8];
};
void agx_mu_order_note(struct agx_mu_order *o, unsigned job);
/* 1 when the notes are exactly 0, 1, .. n-1 (submitted in the order of the sets, back to back) */
int agx_mu_order_is_sequential(const struct agx_mu_order *o);

/* the buffer table of one render instance (task F, CTX0-MAP): two lines (the console line limit is 768 characters, one line would be cut) "agxfw multi: slot K (ctx C) buffers [name ctx0-VA user-VA bytes] part 1 of 2: KQ_TA 0x... - 0x20000; ..." together with every buffer, the VA it
 * has in context 0 (the monitor's tables; "-" when it is not mapped there), the VA in the instance's user context ("-" when not mapped there) and its size; an alias mapping is a row of its own
 * ("PMB+alias", the VA of the second mapping, in the contexts the buffer is in). A hardware fault VA is looked up in this line to name the buffer; the requestor names the unit. Returns the length. */
struct agx_mu_bufrow {
    const char *name;
    uint64_t c0_va, u_va; /* 0 = not mapped in that context */
    uint32_t bytes;
};
int agx_mu_bufs_line(char *out, size_t cap, unsigned slot, unsigned ctx, unsigned part, const struct agx_mu_bufrow *rows, unsigned n);

/* A type-6 request names the HW-buffer ID (slot) of the heap that wants to grow: the owner is the instance whose PM_PAGES (HW-buffer ID) equals it. -1 = none (or ambiguous). */
int agx_mu_pick_owner(uint32_t slot, const uint32_t *hwbuf_id, unsigned n);

/* what a render boot lacks for a compute job (test b): every bit of the compute boot word 818941774 (0x30d00f4e) that the render word 1614 (0x64e) does not have, by name, and the
 * kernel-table fact. have_* are the monitor's own flags of the boot (struct agx_fwboot_in). Returns the number of items; the text is "a, b, c" in out. */
struct agx_mu_boot {
    int perf_tables, dvfs_caps, dvfs_nolimit, dvfs_lim1_off, dvfs_fixcaps, dvfs_perf_pct, dvfs_util; /* 256, 2048, 0x100000, 0x400000, 0x800000, 0x10000000, 0x20000000 */
    int kern_built;               /* the kernel of test b is in the image's table */
    int gen_layout, dm_done;      /* boot bit 64, a completed `dmring` */
};
unsigned agx_mu_missing_for_compute(const struct agx_mu_boot *b, char *out, size_t cap);

/* ---- the jobs of a boot, as the log says what any two of them share ----
 * Every render job the monitor kicks (the single instance's `render 6`, a slot's RUN, the jobs of test a) is noted here; before the next one the monitor prints two lines "agxfw multi share:" that
 * name both jobs and say, item by item, what they share. Pure: filled by the caller, formatted here. */
#define AGX_MU_PLACE_SLOT0 0
#define AGX_MU_PLACE_SLOT1 1
#define AGX_MU_PLACE_SINGLE 2 /* the monitor's single instance (context 0, `agxfw render 3`) */
struct agx_mu_job {
    unsigned idx;               /* 1-based number of the kick in this boot, over every instance; 0 = no job */
    int place;                  /* AGX_MU_PLACE_* */
    unsigned ctx, q_ta, q_3d, hwbuf, uma_slot, set;
    unsigned bound_after;       /* jobs kicked when this instance's channels (record 0xf) were registered */
    int adopted_from;           /* -1 none, else the place whose staging arena this instance took over */
    int done;                   /* outcome (known after the wait) */
    unsigned partial;           /* S1 +70 after the job: TA suspends = partial renders */
};
struct agx_mu_hist {
    unsigned kicked;            /* jobs kicked so far */
    struct agx_mu_job last;     /* the previous job (idx 0 = none) */
    unsigned partial_idx;       /* number of the last job that had partial renders (0 = none) */
    unsigned since, hung_since; /* jobs kicked since that job, and how many of them did not complete */
    unsigned single_bound;      /* the single instance's bound_after */
    int single_bound_set;
};
const char *agx_mu_place_name(int place);
/* what the two jobs share; cur->idx / prev->idx are the kick numbers (cur may still be 0: not kicked yet) */
struct agx_mu_shared {
    int same_instance, ctx, q_ta, q_3d, hwbuf, uma, arena;
    int registered_before_prev;  /* cur's channels were registered before prev was kicked (bound_after < prev.idx) */
};
void agx_mu_shares(const struct agx_mu_job *prev, const struct agx_mu_job *cur, struct agx_mu_shared *o);
/* the two lines (part 1 / 2) for the job about to be kicked after h->last; part 1 alone when it is the first job. Returns the length. */
int agx_mu_share_line(char *out, size_t cap, unsigned part, const struct agx_mu_hist *h, const struct agx_mu_job *cur);
/* the job is kicked: stamps its number (h->kicked + 1) into *cur, remembers it as `last`; counts it into `since` when a partial-render job precedes */
void agx_mu_hist_kick(struct agx_mu_hist *h, struct agx_mu_job *cur);
/* its outcome is known: updates last, partial_idx, hung_since */
void agx_mu_hist_done(struct agx_mu_hist *h, int done, unsigned partial);

#endif
