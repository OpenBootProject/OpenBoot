// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Firmware->host ring drain: the consumer side of the event, trace, statistics and log rings of role 0 (the AIC 450 ack, sgx idx 4),
 * and the type-1 stamp masks of the event ring.
 *
 * Sources:) and 25.1
 * (:2270-2325, the read-index store is the one acknowledgement: DMB, u32 store, PROVEN at byte level); G-2 3.6; G-3 sec 2-4
 * (type-1 layout, PROVEN). Labels below: "D 27.3" =, "G-3" =
 *
 * What is PROVEN: entry 0x48 bytes; read index = header dword 0 (the host stores it), write index = header dword 8 (+0x20, the firmware
 * stores it); per ring slot count and type mask (table in agx_fwring.c); table-2 entries 16..24 hold the headers and records.
 * What is INFERRED: the e18/e19 header assignment (trace/statistics) and the packing of the nine log headers in e17 and records in
 * e21 (D 27.3 gives sizes, 9 x 0x30 and 9 x 0x4800; the order is the table order, design 6.3). A swap shows as a type-outside-mask
 * stop of that ring, never as silent corruption: the drain never writes anything but the read index.
 *
 * UNRESOLVED (DMA coherence, design U-7 / X-05, Ruling D-3): the write-index read and the 0x48-byte entry copy assume the CPU sees
 * the firmware's stores. agx_os has no invalidate operation, so on a non-coherent SoC the drain can read a stale write index or entry.
 * The question that resolves it is X-05 ('does the GFX ASC / GPU snoop the CPU caches on T6050'); if the answer is 'not coherent', an
 * agx_os invalidate is needed before the write-index read and before the entry copy.
 * Not enough on its own (final-review L-4, FR3-LOWS): the drain stores the read index (header +0x00) and cleans it, while the firmware writes the
 * write index (+0x20, firmware-owned here) of the same header. Header model: observation com.apple. (read = dword 0, write = +0x20,
 * PROVEN); the nine log headers sit in ONE table-2 entry, e17, at + i*0x30 (PROVEN; packing order INFERRED as labelled above;
 * agx_fwring.c binds them with HDR_BYTES 0x30). Table-2 entries are 64-aligned (pack rule). Consequences:
 *  - the event, trace and statistics headers (each its own 0x30 entry: e16, e18, e19) and the log headers 3, 7, 8 have the read and write word in one
 *    64-byte line and no neighbour's read word in it;
 *  - for log headers i = 0, 1, 2, 4, 5, 6 the write word shares a 64-byte line with the read word of header i+1 (header 0: e17+0x20 with +0x30; header 4:
 *    +0xe0 with +0xf0; for i = 1, 2, 5, 6 the write word is not even in its own read word's line), so a clean after the read-index store of header i+1
 *    can write back a stale CPU copy of the write index of header i over a newer firmware value.
 * If X-05 says "not coherent", the remedy is a non-cacheable mapping of the whole header area (all of e17 and e16, e18, e19), not clean + invalidate
 * (agx_submit.h states the same for the devctl header, whose offsets satisfy mod 64 <= 0x1c).
 * Open item, no code effect while X-05 is open: the mapping attribute of the ring headers is a design decision the design files do not make.
 *
 * The driver NEVER writes a record or the write index (FW0 11d item 8). Single consumer: the poll timer DPC (design 6.5), so the
 * set needs no lock; take_stamps is called from the same context. */
#ifndef AGX_FWRING_H
#define AGX_FWRING_H

#include <stdbool.h>
#include "agx.h"
#include "agx_fwinit.h"

#define AGX_FWRING_ENTRY 0x48u /* D 27.3 [PROVEN] */
#define AGX_FWRING_DWORDS (AGX_FWRING_ENTRY / 4)
#define AGX_FWR_MEMREQ_Q 8u /* type-6 entries kept apart (struct agx_fwring_set.memreq_q) */
#define AGX_FWRING_LOGS 9u     /* D 27.3 [PROVEN]: nine log rings, headers contiguous in e17, records in e21 */

enum agx_fwring_kind {
    AGX_FWR_EVENT,
    AGX_FWR_TRACE,
    AGX_FWR_STATS,
    AGX_FWR_LOG0, /* .. AGX_FWR_LOG0 + 8 */
    AGX_FWR_COUNT = AGX_FWR_LOG0 + AGX_FWRING_LOGS
};

/* firmware->host entry types the host decodes (dword 0) */
#define AGX_FWR_TYPE_STAMPS 1u  /* event ring: 128-bit stamp mask at +0x04..+0x10  G-3 sec 2 [PROVEN] */
#define AGX_FWR_TYPE_FAULT 4u   /* event ring: fault record, w1/w2 sequence, w3 slot  FW0 11d item 4 [PROVEN] (design 5.7); it is also
                                 * the firmware's restart record (VR2 Q4: dwords 1-2 = a firmware qword, dword 3 = stamp index or
                                 * 0xffffffff, dwords 4-17 = 0): the meaning of the qword is UNRESOLVED (question U-16-Q: what is the
                                 * firmware qword at +0x4ad0 of the 0xe730 region?) */
#define AGX_FWR_TYPE_CHAN_ERR 7u /* event ring: channel error  G-3 sec 6 [PROVEN]; VR2 Q4 [PROVEN static analysis agx kext code drain:292]:
                                  * dword1 K < 5, dword2 arg2 < 3, dword3 stamp index, dword4 stamp value.
                                  * dword3 must be 0xffffffff or < numStamps, else the kext panics "Ring entry contains bad data"
                                  * [PROVEN VR2 Q4, drain:298-299]. numStamps of this firmware is UNRESOLVED (question: what does
                                  * getNumStamps return on T6050 g17s, and where does the host learn it?), so the drain does NOT check
                                  * this bound and acks such an entry; any consumer that indexes with stamp_idx must bound it itself. */
#define AGX_FWR_TYPE_MEM_REQ 6u  /* host replies with devctl 8 (macOS, agx kext code [PROVEN]); not sent here, UNRESOLVED */
#define AGX_FWR_TYPE_UMA_REQ 9u  /* host work queue; the reply is UNRESOLVED (VR2 Q4: open) */
#define AGX_FWR_TYPE_RT_DONE 0xfu /* host replies with devctl 0x21 (macOS, drain:690-706 [PROVEN]); not sent here */
#define AGX_FWR_CHAN_ERR_KINDS 5u /* K < 5    [PROVEN drain:292]: outside it the kext panics "Ring entry contains bad data" */
#define AGX_FWR_CHAN_ERR_ARG2 3u  /* arg2 < 3 [PROVEN drain:292] */
#define AGX_FWR_STAMP_MAX_ITEMS 5u /* u16 at +0x14: more than five packed items is a protocol error  G-3 sec 2 [PROVEN] */
#define AGX_FWR_STAMP_DWORDS 4u    /* 128 stamp indices = 4 x 32 bits, index = 32*k + bit  G-3 sec 2 [PROVEN] */

struct agx_fwring {
    volatile uint32_t *hdr; /* header: [0] read (host stores), [8] write (firmware stores) */
    const uint8_t *data;    /* slots x 0x48 bytes, firmware-written */
    uint32_t slots;
    uint64_t mask;          /* bit t set = entry type t accepted */
    _Bool stopped;          /* protocol error seen: not drained again until the next bind */
    uint32_t consumed, proto_err;
};

/* decoded type-7 entry (VR2 Q4). dword 3 is kept as it is. PROVEN bound: 0xffffffff or < numStamps (the kext panics otherwise,
 * VR2 Q4 drain:298-299). numStamps is UNRESOLVED (what does getNumStamps return on T6050 g17s, and where does the host learn it?),
 * so the drain does not check it and acks such an entry: a consumer that indexes with stamp_idx must bound it itself. */
struct agx_fwr_chan_err {
    uint32_t kind, arg2, stamp_idx, stamp_val;
};

/* decoded type-4 entry (VR2 Q4): dwords 1-2 as a little-endian qword (dword 1 low), dword 3 as it is. The dword-3 bound (0xffffffff or
 * < numStamps) is INFERRED (recon-unk-Q4.md:46, drain:218-221; not re-checked by VR2); numStamps is UNRESOLVED (see struct
 * agx_fwr_chan_err), the drain does not check it and acks the entry: a consumer must bound stamp_idx itself. */
struct agx_fwr_restart {
    uint64_t fw_qword; /* meaning UNRESOLVED (U-16-Q) */
    uint32_t stamp_idx;
};

/* statistics type 0x19 (K recordStatisticsEntryFromFW c24614:216-611, F1 0x1211c, rt-fw-prep-report.md): dw1:2 timestamp in 24 MHz ticks, dw8 the new GPU
 * perf state (< 16; index 0 = OFF, 1..15 = P1..P15 of the firmware table), dw16 the percent of the interval booked to OFF. The only GPUPH feed of this firmware
 * (no sender of type 0x10). Residency of state s = ticks[s] / 24e6 s. [analysis_proven; dw16 = "percent powered off" hypothesis] */
#define AGX_FWR_STAT_PERF 0x19u
#define AGX_FWR_GPUPH_STATES 16u
struct agx_fwr_gpuph {
    uint64_t ticks[AGX_FWR_GPUPH_STATES]; /* time per state since the bind (the first entry opens the first interval) */
    uint32_t enter[AGX_FWR_GPUPH_STATES]; /* transitions into the state */
    uint64_t prev_ts;
    uint32_t n, bad;                       /* entries taken; entries with a state >= 16 (not booked) */
    uint8_t prev;
};
void agx_fwr_gpuph_add(struct agx_fwr_gpuph *g, const uint32_t e[AGX_FWRING_DWORDS]);
/* devctl 9 payload for an event-7 entry (K drainFirmwareEventRing b9e92c:458-479): p32(0) = e[2], p64(4) = chan_fw_va = the firmware VA of the channel's state
 * record of the queue whose stamp index is e[3] (AGXChannel+0x80; the firmware decrements its +0x54 and the group's +0x14 and runs the group's completion pass at
 * 0: without the reply that group's completions stay deferred), p32(12) = e[4]. A wrong chan_fw_va faults the firmware: the caller must own that mapping. */
void agx_fwr_chan_err_reply(const uint32_t e[AGX_FWRING_DWORDS], uint64_t chan_fw_va, uint8_t payload[60]);
/* devctl 0x21 payload for an event-15 entry (K b9e92c:626-736): p32(0) = FList index e[1], rest 0; the firmware writes the index to MMIO +0x14018 (no wait) */
void agx_fwr_rt_done_reply(const uint32_t e[AGX_FWRING_DWORDS], uint8_t payload[60]);

struct agx_fwring_set {
    struct agx_fwring ring[AGX_FWR_COUNT];
    uint32_t stamps[AGX_FWR_STAMP_DWORDS]; /* OR of the type-1 masks since the last take: a wake-up hint per stamp index, not a completion */
    uint32_t faults, chan_errors, other;
    uint64_t t4_ticks;                     /* FAULTREC3: agx_now_ticks when the newest type-4 entry was dispatched (0 = none yet); the compute wait names how late the host saw it */
    uint32_t ev_type_n[64];                /* event-ring entries dispatched per type (dword 0 below 64: the ring mask allows nothing else); the type-1 stamp entries are only counted here */
    uint32_t last_fault[AGX_FWRING_DWORDS]; /* dwords of the newest type-4 entry */
    struct agx_fwr_chan_err last_chan_err; /* newest accepted type-7 entry */
    struct agx_fwr_restart last_restart;   /* newest type-4 entry */
    _Bool restart_latched;                 /* set by type 4, cleared only by agx_fwring_bind (the kext drops 6 and 9 after a type 4,
                                            * drain:255, :471) */
    uint32_t dropped_after_restart;        /* types 6 and 9 seen while latched: acked and counted, not dispatched, not counted in `other` */
    uint32_t replies_owed;                 /* accepted types 6, 7, 9, 0xf (not the dropped ones): the kext answers them with a devctl this
                                            * driver does not send (devctl 8, 9, 0x21; type 9 UNRESOLVED), none is on the allowlist (AU1-7) */
    uint32_t owed_logged;                  /* bit t set = the owed-reply line of type t was logged since the bind */
    uint32_t memreqs;                      /* type-6 entries (heap growth requests) dispatched since the bind; gate 10 (agx_render.h) answers them with devctl 8 */
    uint32_t memreq[AGX_FWRING_DWORDS];    /* the dwords of the newest one */
    uint32_t memreq_q[AGX_FWR_MEMREQ_Q][AGX_FWRING_DWORDS]; /* the dwords of the last AGX_FWR_MEMREQ_Q of them: request n (1-based) is at [(n - 1) % AGX_FWR_MEMREQ_Q]. Two contexts' requests can arrive in ONE drain
                                            * (each names its HW-buffer ID, dword 2); `memreq` alone kept only the newest, so the older request was answered for the newer one's owner */
    struct agx_fwr_gpuph gpuph;            /* statistics type 0x19 booked per perf state (not counted in `other`) */
    _Bool bound;
    uint8_t role; /* 0, or 1 for the role-1 firmware's rings (agx_fwring_bind_role) */
    /* quiet mode (agx_fwring_drain_quiet, `agxfw render 19`: no log line while a pass is timed): the log lines of a drain are not written, counted in
     * `muted` instead; a protocol-error stop keeps the entry it stopped on in muted_stop for the caller to print later */
    _Bool quiet;
    uint32_t muted;
    uint32_t muted_stop_kind;
    const char *muted_stop_why;
    uint32_t muted_stop[AGX_FWRING_DWORDS];
};
#define AGX_FWR_OTHER_LOGGED 24u /* counted-only entries logged per bind */

/* Bind the rings of role 0 to table-2 entries 16..24 of fw (D 27.3): clears *s first. AGX_EINVAL: NULL, or fw not allocated
 * (agx_fwinit_alloc not done); AGX_EUNRESOLVED: role != 0 (role 1 is not booted, D 22.8); AGX_EIO: a table entry does not have
 * the size D 27.3 gives (nothing bound). No hardware access. */
agx_status agx_fwring_bind(struct agx_fwring_set *s, const struct agx_fwinit *fw);
/* The same for the rings of `role` (1: table-2 entries 26..34, only with params.fw1_present, else AGX_EUNRESOLVED; role > 1: AGX_EINVAL) */
agx_status agx_fwring_bind_role(struct agx_fwring_set *s, const struct agx_fwinit *fw, unsigned role);

/* Drain every bound ring that is not stopped, at most `slots` entries each; returns the entries consumed (acked). Per entry:
 *   - read or write index >= slots: stop the ring, proto_err++, nothing consumed (Review Focus 1);
 *   - copy the 0x48 bytes (after an acquire barrier that follows the write-index read);
 *   - type outside the ring's mask: stop the ring, proto_err++, log the 18 dwords, NO ack;
 *   - event type 1 with n > 5: same stop, no ack, no stamp taken;
 *   - event type 7 with K >= 5 or arg2 >= 3 (the kext panics on it, VR2 Q4): same stop, no ack, nothing counted;
 *   - otherwise ack (read + 1 mod slots, dmb ish, u32 store of the read index) and then dispatch the copy: event type 1 ORs the
 *     four mask dwords into stamps[] (items ignored, zero-bitmap continuations signal nothing), type 4 latches last_fault, also
 *     decodes last_restart and sets restart_latched (cleared only by agx_fwring_bind), and counts faults; while the latch is set,
 *     types 6 and 9 are acked and counted in dropped_after_restart only (not dispatched, not in `other`, no reply owed); type 7
 *     decodes last_chan_err and counts chan_errors; anything else accepted counts in `other`. Accepted types 6, 7, 9 and 0xf
 *     count in replies_owed and log the "owes a devctl reply ... (UNRESOLVED)" line once per type per bind.
 * Never writes a record or the write index. */
unsigned agx_fwring_drain(struct agx_fwring_set *s, agx_os *os);

/* The same drain with every log line muted (counted in s->muted; nothing else differs: acks, dispatch and counters are the normal ones). Muted lines are lost
 * except the entry of a protocol-error stop (muted_stop) and, for a type-6 request, the dwords in s->memreq. The once-per-bind "owes a devctl reply" line is
 * not marked as logged, so the next normal drain that sees that type writes it. */
unsigned agx_fwring_drain_quiet(struct agx_fwring_set *s, agx_os *os);
/* the dwords of the n-th type-6 entry since the bind (n is 1-based, as `memreqs` counts them); NULL when n is 0, not seen yet, or more than AGX_FWR_MEMREQ_Q behind the newest (overwritten) */
const uint32_t *agx_fwring_memreq_nth(const struct agx_fwring_set *s, uint32_t n);

/* Read-only look at the entries [from, to) (ring slot indices, wrapping) of ring `kind`: how many have dword 0 == type. No ack, no log, no store; *bad is set (and
 * the count so far returned) when an index is >= the ring's slot count. For the timed poll of `render 19`: the event ring's write index word moves for every
 * stamp entry, only a type-6 entry needs service. */
unsigned agx_fwring_peek_type(const struct agx_fwring_set *s, unsigned kind, uint32_t from, uint32_t to, uint32_t type, _Bool *bad);
/* The write-index word (header dword 8, firmware-stored) and the read-index word (dword 0, host-stored) of ring `kind`; NULL when not bound */
const volatile uint32_t *agx_fwring_write_word(const struct agx_fwring_set *s, unsigned kind);
const volatile uint32_t *agx_fwring_read_word(const struct agx_fwring_set *s, unsigned kind);

/* Return the OR of the type-1 masks since the previous take and clear it. Same context as the drain. */
void agx_fwring_take_stamps(struct agx_fwring_set *s, uint32_t out[4]);

/* bound and no ring stopped: the precondition for wanting AIC 450 (agx_irq_line_wanted_with) */
_Bool agx_fwring_ready(const struct agx_fwring_set *s);

/* ---- 0xe730 recovery packet and GPU MMU fault record (plan AU3-4, closes U-16f statically; VR3 Q6, design A.6) ----
 * PROVEN (asm getFirstMMUFaultStatus <kext address>-0xbc27e0, getMMUFaultInfo <kext address>-0xbb81c8, drain case 4 agx
 * kext code and <kext address>-0xb75988, fw 6780:542-547, :664-670, strings at <kext address>). The recovery packet
 * lives in the 0xe730 region (init qword 22, table-2 entry 13). INFERRED: the names of status bits 4, 8:7 and 29:23 (they are the kext's report
 * keys, not a hardware document), PA = gfx_base + offset as a linear device map. UNRESOLVED (Q-A3 addendum, U-16f-HW1): the meaning of bits
 * 22:17, of the select index, whether a barrier is needed between the select write and the loads, and the retirement of the fault entry. */
#define AGX_E730_RCV_FLAG 0x4a9cu   /* u32, non-zero -> accel+0x1c860 bit 3  [PROVEN] */
#define AGX_E730_RCV_A8 0x4aa8u     /* u32 -> accel+0x1c780  [PROVEN] */
#define AGX_E730_RCV_KIND 0x4aacu   /* u32 restart kind k; class = byte k of 0x0000000605040202 for k <= 4, else 2  [PROVEN] */
#define AGX_E730_RCV_SELECT 0x4ab0u /* u64 fault select source v  [PROVEN] */
#define AGX_E730_RCV_B8 0x4ab8u     /* u64, the firmware's OR of three words  [PROVEN] */
#define AGX_GFX_OFF_MMU_FAULT_SEL 0xd800u  /* W, 64-bit, from AGX_GFX_WIN_BASE  [PROVEN] */
#define AGX_GFX_OFF_MMU_FAULT_STAT 0xd8c0u /* R, 64-bit  [PROVEN] */
#define AGX_GFX_OFF_MMU_FAULT_ADDR 0xd8c8u /* R, 64-bit  [PROVEN] */

struct agx_fwr_recovery {
    uint32_t flag, a8, kind;
    uint8_t kind_class;
    uint64_t select_src, b8;
};

/* Read the five fields from the 0xe730 region (a host pointer to its base, at least 0x4ac0 bytes; the caller owns the bound). A pure copy:
 * no MMIO, no write. The packet is valid only for a type-4 entry that passes the kext's stale check (vtable +0x1c8 on the entry's dwords 1-2,
 * drainFirmwareEventRing:222-228, [PROVEN]: the kext panics "Stale recovery packet" otherwise); what +0x1c8 compares (likely the +0x4ad0 qword)
 * is INFERRED and UNRESOLVED (U-16), so a caller must not trust the fields before that check is modelled. */
void agx_fwr_recovery_decode(const void *e730, struct agx_fwr_recovery *out);

/* select = ((v >> 2) & 0xf) | ((v & 3) << 18)  [PROVEN asm 0xbc27a4: ubfx x9,x8,#2,#4; bfi x9,x8,#18,#2] */
uint64_t agx_fwr_fault_select(uint64_t select_src);

struct agx_mmu_fault {
    bool valid;
    uint8_t reason, is_read, level, requestor, f22_17, sideband;
    uint64_t addr;
    const char *reason_str;
};

/* Decode the status word (low 32 bits) and the address word. Bit 0 clear: returns false and leaves *out untouched, as getMMUFaultInfo
 * leaves its output untouched. Otherwise true: reason = bits 3:1 (string index min(reason, 5)), is_read = bit 4, level = bits 8:7,
 * requestor = bits 16:9 (reported as a number; the 256-entry kG17BifRequestorInfo names are not copied), f22_17 = bits 22:17 (unnamed),
 * sideband = bits 29:23, addr = (addr_word & (2^42 - 1)) << 6. *out may be NULL (validity only). */
bool agx_mmu_fault_decode(uint64_t status, uint64_t addr_word, struct agx_mmu_fault *out);

/* The kext's read sequence through agx_wr64 / agx_rd64 at dev->gfx_base: write the select (agx_fwr_fault_select(select_src)) to +0xd800, read
 * +0xd8c8 into *addr_word, read +0xd8c0 into *status; no barrier and no write after, in the kext's order. AGX_EINVAL for NULL.
 * NOT called from agx_fwring_drain (the poll DPC in agx_wddm.c) or any armed path: the select write waits for Q-A3 and the maintainer's decision (U-16f-HW1). */
agx_status agx_mmu_fault_read(agx_dev *dev, uint64_t select_src, uint64_t *status, uint64_t *addr_word);

#endif
