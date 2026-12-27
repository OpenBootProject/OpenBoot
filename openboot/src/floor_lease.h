/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The lease of the GPU clock floor: a dead-man outside Windows (hypercall EL2_HVC_FID_GPU_FLOOR). Our GPU driver can hold the GPU at a high clock through one
 * word of the GPU firmware's config block. The word stays in memory when Windows freezes, so the driver may raise it only while it holds a lease here, and EL2
 * writes 0 to it when the lease runs out, when the GPU is hot or has no fresh reading, when the thermal guard is not NORMAL, or when it finds the word raised without
 * a lease (a driver thread that was held up between its renewal and its write).
 *
 * What EL2 can write: the value 0, to the one registered address, only to end a held lease or to clear a floor without one. The address must be a 4-byte aligned word of the range EL2 itself
 * gave the driver at the hand-over (the persistent pool, pair 6 of the type-18 record): guest RAM that Windows never allocates. No registration: nothing is read or written.
 *
 * Pure: types.h, no clock (now_ms is an argument), no lock (the caller holds one), no print. Memory goes through struct fl_mem.
 * Shim reason: Windows has no driver of its own that could watch ours; exit path: the GPU firmware's own thermal limits get their inputs and the fixed floor goes away. */
#ifndef FLOOR_LEASE_H
#define FLOOR_LEASE_H

#include "types.h"

#define FL_VERSION 1u
#define FL_LEASE_MS 2000u   /* one renewal lasts this long; the driver renews at least once a second */
#define FL_GPU_AGE_MS 2000u /* an older GPU reading is none */
#define FL_GPU_MAX_MC 85000 /* above this the lease ends */

/* x1; x2 and x3 as named. Everything else answers FL_E_OP. */
enum fl_op {
    FL_OP_PROBE = 0,      /* -> FL_VERSION */
    FL_OP_REGISTER = 1,   /* x2 = physical address of the word, x3 = start token: not 0 and larger than at every earlier registration (the counter at the driver start) */
    FL_OP_RENEW = 2,      /* before every raise and at least once a second while the floor is up */
    FL_OP_RELEASE = 3,    /* the driver wrote its 0: no lease, the registration stays */
    FL_OP_UNREGISTER = 4, /* first call of a driver start, before it uses the pool, and last call of a driver stop: a lease or a floor that stands ends with a 0, the address is forgotten */
};

/* x0 of REGISTER, RENEW, RELEASE and UNREGISTER; also why the last lease ended (FL_E_EXPIRED and up are no answers) */
enum fl_why {
    FL_OK = 0,
    FL_E_NOREG = 1,   /* not registered */
    FL_E_ADDR = 2,    /* address refused */
    FL_E_AGAIN = 3,   /* this driver start has registered already */
    FL_E_NOTEMP = 4,  /* no fresh GPU reading */
    FL_E_HOT = 5,     /* GPU above FL_GPU_MAX_MC */
    FL_E_GUARD = 6,   /* the thermal guard is not NORMAL, or blind */
    FL_E_TOKEN = 7,   /* no new driver start: the token is 0 or not larger than an earlier one */
    FL_E_NOTZERO = 8, /* the word does not hold 0: not an idle floor word */
    FL_E_OP = 9,      /* no such op */
    FL_E_EXPIRED = 10, /* the driver did not renew in time */
    FL_E_PARK = 11,    /* the guest stopped */
    FL_E_UNREG = 12,   /* unregistered with a lease held */
    FL_E_STRAY = 13,   /* the word was not 0 and no lease was held */
    FL_WHY_N
};

/* what EL2 knows at now_ms */
struct fl_env {
    bool gpu_fresh; /* every GPU sensor has a reading of at most FL_GPU_AGE_MS */
    s32 gpu_mc;     /* the hottest one */
    bool guard_normal;
};

struct fl_mem {
    u32 (*load)(u64 addr);
    void (*zero)(u64 addr); /* stores the 32-bit value 0 and cleans the line to memory */
};

enum fl_state { FL_ST_NONE = 0, FL_ST_IDLE, FL_ST_HELD, FL_ST_CLEARED }; /* no registration / registered, no lease / held / EL2 wrote 0 since the last good renew */

/* read by the monitor without the lock: every member is one aligned word */
struct floor_lease {
    u64 pool, pool_len; /* the driver's range; 0: every address is refused */
    u64 addr;           /* 0: not registered */
    u64 token;          /* the largest token taken */
    u64 until_ms;       /* the end of the held lease */
    u32 state;          /* enum fl_state */
    u32 why;            /* why EL2 wrote the last 0, FL_OK none yet */
    u32 renews, refused, cleared;
    u32 stray; /* floors cleared without a lease, not in `cleared` */
};

void fl_init(struct floor_lease *l, u64 pool, u64 pool_len);
u64 fl_call(struct floor_lease *l, const struct fl_mem *m, const struct fl_env *e, u64 now_ms, u64 op, u64 a, u64 b);
/* Periodically while the guest runs. true: the word was zeroed. */
bool fl_check(struct floor_lease *l, const struct fl_mem *m, const struct fl_env *e, u64 now_ms);
/* The guest is stopped for good. true as fl_check. */
bool fl_park(struct floor_lease *l, const struct fl_mem *m);
const char *fl_why_name(u32 why);

#endif
