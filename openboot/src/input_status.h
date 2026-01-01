/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The built-in input status page: written by the input core (raw key and touch report rings, MTP state),
 * read by the debug monitor. Shared by the main image and the debug core, so it holds only the layout and
 * static inline helpers.
 */

#ifndef INPUT_STATUS_H
#define INPUT_STATUS_H

#include "types.h"

#define INPUT_STATUS_MAGIC   0x3154535455504e49ULL /* "INPUTST1" */
#define INPUT_STATUS_VERSION 4 /* 3: input_ext.tick (INPUT_SVC=tick counters); 4: the launch helper fields (core.helper_*, tick.launch_gap_max_us) */
#define INPUT_KEY_SLOTS 64
#define INPUT_KEY_DATA 64
#define INPUT_TOUCH_SLOTS 256
#define INPUT_TOUCH_DATA 544
#define INPUT_CMD_SLOTS 16
#define INPUT_REC_TRUNC 0x01
#define INPUT_IFACES 8          /* ifc[] index: iface, 7 for iface >= 7 */
#define INPUT_N_HIST 16         /* n_hist[] index: finger count byte, 15 for >= 15 */
#define INPUT_TOUCH_HDR 38
#define INPUT_TOUCH_FINGER 30
#define INPUT_TRANS_SLOTS 128
#define INPUT_KEYLOG_SLOTS 128
#define INPUT_OTHER_SLOTS 64
#define INPUT_OTHER_DATA 24

enum { INPUT_RING_NONE, INPUT_RING_KEY, INPUT_RING_TOUCH, INPUT_RING_TRANS, INPUT_RING_KEYLOG };
enum { INPUT_STATE_OFF, INPUT_STATE_SETTLING, INPUT_STATE_SERVICED, INPUT_STATE_UNSERVICED, INPUT_STATE_STARTING,
       INPUT_STATE_FAULTED, INPUT_STATE_HANDED /* obhid.sys claimed MTP (el2_obhid.h): no EL2 code services it again */ };
enum { INPUT_IDLE_NONE, INPUT_IDLE_SPIN, INPUT_IDLE_WFI };
enum { INPUT_SNAP_XMIN, INPUT_SNAP_XMAX, INPUT_SNAP_YMIN, INPUT_SNAP_YMAX, INPUT_SNAP_NMAX, INPUT_SNAP_PMAX,
       INPUT_SNAPS };
enum { MTP_D_OFF, MTP_D_HOLD, MTP_D_MAP, MTP_D_DART, MTP_D_POOL, MTP_D_START, MTP_D_RUN, MTP_D_FAIL };
enum { MTP_TP_OFF, MTP_TP_AFE, MTP_TP_WATCH, MTP_TP_DONE, MTP_TP_GIVEUP };
enum { MTFW_NONE, MTFW_OK, MTFW_CORRUPT };
enum { INPUT_LOAD_PENDING, INPUT_LOAD_OK, INPUT_LOAD_NO_BLOB, INPUT_LOAD_CORRUPT, INPUT_LOAD_NO_POOL,
       INPUT_LOAD_TX_STUCK, INPUT_LOAD_NO_REPORTS, INPUT_LOAD_NOT_AT_LAUNCH, INPUT_LOAD_DRIVER_FAILED };
enum { INPUT_CMD_NONE, INPUT_CMD_KBD_BACKLIGHT, INPUT_CMD_HAPTIC, INPUT_CMD_KBD_LEDS };
enum { INPUT_CMD_PENDING, INPUT_CMD_DONE, INPUT_CMD_UNSUPPORTED };

struct input_rec_hdr {
    u32 seq, t_ms;
    u8 iface, flags;
    u16 len, report_len;
    u8 rsvd[18];
}; /* 32 */

struct input_key_rec {
    struct input_rec_hdr h;
    u8 data[INPUT_KEY_DATA];
}; /* 96 */

struct input_touch_rec {
    struct input_rec_hdr h;
    u8 data[INPUT_TOUCH_DATA];
}; /* 576 */

struct input_cmd {
    u32 seq;
    u16 kind, status;
    u32 arg0, arg1;
}; /* 16 */

struct input_ifc {
    u32 reports, other;
}; /* 8 */

/* The service core's own block: written by input_poll_once / input_core_main (and the fault vectors) outside input_capture, so
 * stats_seq does not cover it. Every field is an aligned word of at most 8 bytes that the reader takes with one load of its own;
 * values loaded one after the other may come from different rounds. */
struct input_core_stats { /* filled by the service core, 80 */
    u64 svc_calls, svc_ticks_max, svc_ticks_sum, gap_ticks_max;
    u32 idle_mode, wake_max;
    u64 fault_esr, fault_elr, fault_far;
    u32 fault_count;
    u32 helper_cpu;    /* INPUT_SVC=tick: the launch helper's cpu (input_loop.c); 0 = none, cpu0 is the boot core and never the helper */
    u32 helper_runs;   /* the helper's loop passes, each one a call of el2_work_tick */
    u32 helper_vcpu_ms; /* counter ms from the helper's start to its becoming the vCPU on the guest's CPU_ON; 0 while it still serves */
};

/* INPUT_SVC=tick: the service round is hosted in the vCPU tick (input_svc_tick.c). Aligned words, each taken with one load, not covered
 * by stats_seq. runs, ticks_sum, ticks_max and bound are written by the holder of the trylock only; busy and gated by any vCPU (atomic adds). All zero
 * in a `core` image. */
struct input_tick_stats {
    u64 ticks_sum;       /* CNTPCT ticks spent inside runs: the whole call, service rounds and the PHY-kick poll */
    u32 runs;            /* runs done */
    u32 ticks_max;       /* the longest single run, CNTPCT ticks */
    u32 gated;           /* ticks that found the last run younger than the period and left */
    u32 bound;           /* runs that stopped at the round bound while the last round still found work */
    u32 busy;            /* ticks that found the lock held by another vCPU and left (never spun) */
    u32 launch_gap_max_us; /* the longest spacing of the launch helper's two el2_work_tick calls (the first from its start), the last one up to its becoming a vCPU */
}; /* 32 */

struct input_key_stats {
    u8 usage_seen[32]; /* a bit per keyboard usage code seen in an interface-2 id-1 report */
    u8 mods_or, vendor_or;
    u8 rsvd[14];
}; /* 48 */

struct input_touch_stats {
    u32 frames75, frames_other;
    u32 n_hist[INPUT_N_HIST];
    s16 x_min, x_max, y_min, y_max;
    u16 m_max, p_max;
    u8 n_max, prev_n, prev_b23, rsvd0;
    u8 hdr_min[40], hdr_max[40]; /* bytes 0..37 used */
    u8 fin_min[32], fin_max[32]; /* bytes 0..29 used */
    u8 rsvd1[24];
}; /* 256 */

/* A frame that no ring stores, kept once however often it repeats. data = the first min(size, 24) payload bytes,
 * inner header included. seq = absolute index + 1; a repeat rewrites count and t_last under the same seqlock. */
struct input_other_rec {
    u32 seq, t_first, t_last, count;
    u8 iface, rsvd0;
    u16 flags, len, size;
    u8 data[INPUT_OTHER_DATA];
}; /* 48 */

/* Everything after the report rings. Single writer (the service core). The counters and ranges are plain words that the
 * reader takes with one copy of the first 512 bytes, accepted only when stats_seq is even and unchanged around the copy
 * (input_stats_stable); a seq that stays odd means the writer stopped inside an update. The core block is the exception: it is
 * not covered by stats_seq (see input_core_stats), its bytes in that copy are not used. The heads are single aligned
 * 8-byte words the ring readers load on their own. The records (snap, trans, keylog, other) are seqlocked one by one.
 * A keylog record longer than its slot keeps the crc32 of the whole report in the first 4 bytes of h.rsvd. */
struct input_ext {
    struct input_ifc ifc[INPUT_IFACES];              /* +0 */
    struct input_core_stats core;                    /* +64 */
    struct input_key_stats keys;                     /* +144 */
    struct input_touch_stats touch;                  /* +192 */
    u64 trans_head, keylog_head, other_head;         /* +448 */
    u32 stats_seq;                                   /* +472: odd while input_capture updates the counters above */
    u32 rsvd0;                                       /* +476 */
    struct input_tick_stats tick;                    /* +480: INPUT_SVC=tick only; like the core block, outside stats_seq */
    struct input_touch_rec snap[INPUT_SNAPS];        /* +512; h.seq = generation, 0 = never written */
    struct input_touch_rec trans[INPUT_TRANS_SLOTS]; /* +3968 */
    struct input_key_rec keylog[INPUT_KEYLOG_SLOTS]; /* +77696 */
    struct input_other_rec other[INPUT_OTHER_SLOTS]; /* +89984 */
}; /* 93056 */

struct input_status {
    u64 magic;
    u32 version, state;
    s32 cpu;
    u32 settle_ms;
    u64 core_hb, core_hb_t, key_head, touch_head, cmd_head, cmd_tail;
    u8 mtp_state, tp_state, kbd_ready, mtfw;
    u32 mtfw_len, mtfw_crc32, load;
    u32 frames, desync, bad_csum, rx_max, cmd_unsupported, ignored;
    u32 uncaptured; /* offset 112: reports the capture dropped for flags, length or size (not iface, see ignored) */
    /* The obhid claim (el2_obhid.h), in bytes that were reserved (zero on every page, so "never claimed"). claim_req: raised by the
     * claim, taken by the service host. claimed, claim_ms, claim_rc: written once, by the first claim call. */
    u8 claim_req, claimed;
    u16 rsvd_claim;
    u32 claim_ms; /* counter ms (CNTPCT / (CNTFRQ / 1000)) at the first claim call */
    s32 claim_rc; /* what the first claim call returned */
    struct input_cmd cmd[INPUT_CMD_SLOTS];
    struct input_key_rec key[INPUT_KEY_SLOTS];
    struct input_touch_rec touch[INPUT_TOUCH_SLOTS];
    struct input_ext ext;
};

_Static_assert(sizeof(struct input_rec_hdr) == 32, "input record header");
_Static_assert(sizeof(struct input_key_rec) == 96, "input key record");
_Static_assert(sizeof(struct input_touch_rec) == 576, "input touch record");
_Static_assert(offsetof(struct input_status, ignored) == 108, "input ignored offset");
_Static_assert(offsetof(struct input_status, uncaptured) == 112, "input uncaptured offset");
_Static_assert(offsetof(struct input_status, claim_req) == 116 && offsetof(struct input_status, claim_rc) == 124, "input claim offsets");
_Static_assert(offsetof(struct input_status, cmd) == 128, "input cmd offset");
_Static_assert(offsetof(struct input_status, key) == 384, "input key offset");
_Static_assert(offsetof(struct input_status, touch) == 6528, "input touch offset");
_Static_assert(offsetof(struct input_status, ext) == 153984, "input ext offset");
_Static_assert(sizeof(struct input_status) == 247040, "input status page");
_Static_assert(sizeof(struct input_ifc) == 8, "input ifc");
_Static_assert(sizeof(struct input_core_stats) == 80, "input core stats");
_Static_assert(sizeof(struct input_key_stats) == 48, "input key stats");
_Static_assert(sizeof(struct input_touch_stats) == 256, "input touch stats");
_Static_assert(sizeof(struct input_other_rec) == 48, "input other record");
_Static_assert(offsetof(struct input_ext, core) == 64, "input ext core");
_Static_assert(offsetof(struct input_ext, keys) == 144, "input ext keys");
_Static_assert(offsetof(struct input_ext, touch) == 192, "input ext touch");
_Static_assert(offsetof(struct input_ext, trans_head) == 448, "input ext heads");
_Static_assert(offsetof(struct input_ext, stats_seq) == 472, "input ext stats_seq");
_Static_assert(offsetof(struct input_ext, tick) == 480 && sizeof(struct input_tick_stats) == 32, "input ext tick");
_Static_assert(offsetof(struct input_ext, snap) == 512, "input ext snap");
_Static_assert(offsetof(struct input_ext, trans) == 3968, "input ext trans");
_Static_assert(offsetof(struct input_ext, keylog) == 77696, "input ext keylog");
_Static_assert(offsetof(struct input_ext, other) == 89984, "input ext other");
_Static_assert(sizeof(struct input_ext) == 93056, "input ext");

static inline bool input_rec_live(const struct input_rec_hdr *h, u64 idx)
{
    return h->seq == (u32)(idx + 1);
}

/* Reader contract, three reads in this order: read seq (a separate read, never taken from inside the copy),
 * dmb ishld, copy the slot, dmb ishld, read seq again (a separate read). Pass both reads: the copy is whole
 * only if the two are equal, non-zero (0 is the being-rewritten mark) and equal idx + 1. */
static inline bool input_rec_stable(u32 seq_before, u32 seq_after, u64 idx)
{
    return seq_before != 0 && seq_before == (u32)(idx + 1) && seq_after == seq_before;
}

/* A snapshot is whole when its generation was non-zero (written at least once, not being rewritten) and unchanged
 * around the copy. Same three-read order as input_rec_stable. */
static inline bool input_snap_stable(u32 gen_before, u32 gen_after)
{
    return gen_before != 0 && gen_after == gen_before;
}

/* The counters block of input_ext: stats_seq is odd while the writer updates it. */
static inline bool input_stats_stable(u32 seq_before, u32 seq_after)
{
    return !(seq_before & 1) && seq_after == seq_before;
}

static inline const char *input_state_name(u32 v)
{
    static const char *const n[] = {"off", "settling", "serviced", "unserviced", "starting", "faulted", "handed"};
    return v < sizeof(n) / sizeof(n[0]) ? n[v] : "?";
}

static inline const char *input_idle_name(u32 v)
{
    static const char *const n[] = {"none", "spin", "wfi"};
    return v < sizeof(n) / sizeof(n[0]) ? n[v] : "?";
}

static inline const char *input_snap_name(u32 v)
{
    static const char *const n[] = {"xmin", "xmax", "ymin", "ymax", "nmax", "pmax"};
    return v < sizeof(n) / sizeof(n[0]) ? n[v] : "?";
}

static inline const char *input_mtp_name(u32 v)
{
    static const char *const n[] = {"off", "hold", "map", "dart", "pool", "start", "run", "fail"};
    return v < sizeof(n) / sizeof(n[0]) ? n[v] : "?";
}

static inline const char *input_tp_name(u32 v)
{
    static const char *const n[] = {"off", "afe", "watch", "done", "giveup"};
    return v < sizeof(n) / sizeof(n[0]) ? n[v] : "?";
}

static inline const char *input_mtfw_name(u32 v)
{
    static const char *const n[] = {"none", "ok", "corrupt"};
    return v < sizeof(n) / sizeof(n[0]) ? n[v] : "?";
}

static inline const char *input_load_name(u32 v)
{
    static const char *const n[] = {"pending", "ok", "no blob", "blob corrupt", "no pool space",
                                    "dockchannel tx stuck", "no touch reports after 3 tries",
                                    "not finished at launch", "driver failed"};
    return v < sizeof(n) / sizeof(n[0]) ? n[v] : "?";
}

#endif
