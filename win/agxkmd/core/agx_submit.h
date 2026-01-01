// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host submission on the role-0 device-control ring: the allowlisted devctl round trip and the fence (design 6.4, ).
 * One request in flight at a time. A request is complete when the firmware's read index of the ring reaches the index the host
 * published ( [PROVEN loop condition]; the firmware may also move read to the tail on a
 * resync, G-2 3.5 [PROVEN], which lands on the same value for a single request). Devctl has no stamp path (G-3 4.1 [PROVEN]).
 *
 * Coherence (UNRESOLVED, design U-7 / X-05, Ruling D-3): the submit side cleans the entry it pushed and the write index before the
 * kick (the T15 review's carried finding on agx_chan ring_push). The read side (agx_submit_poll reads the firmware-written read index)
 * assumes the CPU sees the firmware's stores; agx_os has no invalidate operation. The question that resolves it is X-05 ("does the
 * GFX ASC / GPU snoop the CPU caches on T6050"); if the answer is "not coherent", an agx_os invalidate is needed before the read.
 * Not enough on its own, though: the header words read (+0x00, firmware-written), cfi (+0x10) and write (+0x20, host-written) lie in one
 * 64-byte line whenever the header sits at offset mod 64 <= 0x1c. A non-coherent answer therefore needs a
 * different mapping of the header (non-cacheable), not clean + invalidate: the clean of `write` would write the CPU's copy of `read` back
 * over a newer firmware value (T16 review L-2). */
/* Caller contract (review M-1): one struct agx_submit per adapter. agx_submit_devctl has a single caller at a time. agx_submit_poll may
 * run from the timer DPC concurrently with agx_submit_wait or agx_submit_devctl on another CPU, but only because of the ordering inside
 * this file: devctl stores target, fence_submitted and *fence, then publishes `pending` with release order; poll reads `pending` with
 * acquire order before target and the read index; completion stores fence_completed before clearing `pending` with release order.
 * tx_lock is not a valid lock for this: agx_udelay and agx_log are forbidden under it, and wait and devctl use both.
 * Exactly ONE context may poll while a request is pending (T16 re-review L-5): poll's check (read == target) and its completion are not one
 * atomic step, so two pollers can complete request N after request N+1 was submitted and report N+1 done. The WDDM glue honours this: the
 * timer DPC is the only caller of agx_submit_poll, and StartDevice waits on agx_submit_fence() instead of calling agx_submit_wait. A
 * caller with no such poller (the host tests, a single thread) may use agx_submit_wait. A second submission in flight needs a captured
 * target/fence in poll plus a compare-and-swap on a sequence number first. */
#ifndef AGX_SUBMIT_H
#define AGX_SUBMIT_H

#include "agx.h"
#include "agx_chan.h"

#define AGX_SUBMIT_DEVCTL_TIMEOUT_US 2000000u /* design 6.4, design value */
#define AGX_SUBMIT_POLL_STEP_US 10u            /* agx_submit_wait granularity */

struct agx_submit {
    uint64_t fence_submitted;  /* counts pushed requests; the value *fence of the latest agx_submit_devctl names */
    uint64_t fence_completed;  /* monotonic; set to fence_submitted only when the read index reached the target */
    uint8_t target;            /* write index published by the pending request (a u8 value) */
    _Bool pending;
    uint32_t timeouts;         /* agx_submit_wait calls that gave up */
};

/* The allowlist of this run: {0x1b} only (Ruling D-16; 0x1b = query SFE tier-3 / THM count, role 0, zero payload, D 13.4 medium).
 * The role-0 opcodes 0x0b, 0x0c, 0x0d, 0x24 and 0x2c are firmware-fatal (FW0 11b item 4 [PROVEN]) and are never in it. */
/* Opcodes whose firmware table byte is 0 are not counted into e718 (FW VA 0xfffffc00000487e8, used at 0xfffffc0000003738-0x3744 and in
 * FUN_36b8:1687-1689; VR 3 V-3 [PROVEN bytes]). A counted record makes FUN_6600 enter FUN_24140 on the next advance unless the host has
 * incremented the cookie (config +0x1c99); the host rule for that increment is UNRESOLVED (VR S3), so only uncounted opcodes are allowed. */
#define AGX_DEVCTL_UNCOUNTED_MASK 0xe000c4040c384001ULL /* bit n = opcode n not counted; FW 0xfffffc00000487e8 [PROVEN bytes, VR V-3] */
_Bool agx_devctl_counted(uint32_t opcode); /* opcode >= 0x40 -> 1 (unknown, treated as counted) */
_Bool agx_submit_devctl_allowed(uint32_t opcode); /* design D-16 {0x1b} and !agx_devctl_counted(opcode); the cookie is never written */
/* ICACHE.md (2026-11-24): the host rule for the cookie, read from the macOS 27.3 kext. AGXFirmware::submitDeviceControl (kext, the
 * analysed 26.x build kext) calls this->vt[+0xae8] = AGXArmFirmware::incrementSchedulerGPUCorePwrAssertCounter (kext:
 * `*(u32 *)(fw->cfg + 0x1c99) += 1; dmb ish`) for every opcode n with bit n of 0x1e0cdbe39cf847ff AND byte n of dcrCommandToPowerAssertion
 * (kext) set, after the entry is copied into the ring and before the write index is published and the doorbell rung [PROVEN, static analysis
 * and bytes]. The intersection is the mask below; every opcode in it is also counted (a subset of !UNCOUNTED, checked by a host test). Among them:
 * 0x08 (PM memory grant reply) and 0x33 (invalidateICache). */
#define AGX_DEVCTL_PWR_ASSERT_MASK 0x1e0c1be390c007feULL
#define AGX_FWCFG_PWR_COOKIE 0x1c99u /* u32 at an odd offset of the config block (fw+0x378, 0x1ca0 bytes) */
_Bool agx_devctl_pwr_asserted(uint32_t opcode); /* opcode >= 0x40 -> 0 */
/* cfg = the CPU view of the config block (at least AGX_FWCFG_PWR_COOKIE + 4 bytes): the u32 there += 1 (byte-wise, little endian, unaligned), then a
 * barrier. Returns the new value. The caller cleans the line for the firmware. */
uint32_t agx_devctl_pwr_cookie_bump(void *cfg);

/* Not allowed -> AGX_EINVAL, ring untouched. A NULL dev/chans/ring, or kicks not enabled (submission_enabled clear, no sender), ->
 * AGX_EINVAL / AGX_EUNRESOLVED before the ring is touched. A request already pending -> AGX_EAGAIN. Else: push the entry on the
 * role-0 devctl ring, clean the entry and the write index, agx_chan_kick(AGX_CHAN_RING_DEVCTL(0)), target = write index after the
 * push, fence_submitted++, *fence = fence_submitted (fence may be NULL). payload is 60 bytes or NULL (zeros).
 * A ring-full push returns AGX_EIO with nothing changed. If the kick fails after the push, the entry cannot be withdrawn (the
 * firmware consumes the ring on any later kick), so the request stays pending, *fence names it and the kick's status is returned;
 * agx_submit_wait then times out and counts unless a later kick delivers it. Nothing in this run re-kicks role 0 (DataMaster is
 * EUNRESOLVED, so no later submit exists): until the firmware moves the read index, agx_submit_devctl stays AGX_EAGAIN for the life of
 * the adapter (T16 review L-3). */
agx_status agx_submit_devctl(agx_dev *dev, struct agx_submit *s, uint32_t opcode, const uint8_t payload[60], uint64_t *fence);
/* Nothing pending or read == target -> fence_completed = fence_submitted, pending = 0, AGX_OK. Still pending -> AGX_EAGAIN. */
agx_status agx_submit_poll(agx_dev *dev, struct agx_submit *s);
/* PASSIVE_LEVEL: poll, then agx_udelay(AGX_SUBMIT_POLL_STEP_US) steps up to timeout_us. AGX_OK when complete, AGX_ETIMEDOUT
 * (timeouts++) otherwise; the request stays pending and a later poll may still complete it. */
agx_status agx_submit_wait(agx_dev *dev, struct agx_submit *s, uint32_t timeout_us);
/* fence_completed, for DxgkDdiQueryCurrentFence */
uint64_t agx_submit_fence(const struct agx_submit *s);
/* The DMA-buffer fence of DxgkDdiQueryCurrentFence (A8-L6, final-review L-6). dxgkrnl reads CurrentFence as the last completed DMA-buffer
 * SubmissionFenceId, so the devctl counter above (fence_completed) is NOT that value and is never reported to it. WDDM fence ids are 32-bit
 * and "after" is serial-number order ((int32_t)(a - b) > 0). Exact rule: agx_dmafence_submit and agx_dmafence_complete always refuse id 0 (0 means
 * nothing), also right after 0xffffffff (A10-COMPL decision: 0 is never a submitted id, so completing it would report "nothing completed" after
 * 0xffffffff had completed); the first id after a zeroed struct must be 1..0x7fffffff (a first id >= 0x80000000 is not "after" 0 and is refused); every later
 * id must be after the last one in serial order. The baseline choice is a design decision and stays open. UNRESOLVED (Microsoft fact, not in
 * this tree): the first SubmissionFenceId dxgkrnl issues after StartDevice and after ResetFromTimeout/RestartFromTimeout, and whether it ever
 * issues 0 at the 32-bit wrap; the WDK header proves only that the ids are UINT. Policy of this driver, no Apple fact:
 * `submitted` only advances, `completed` only advances and never passes `submitted`, and completing id N completes every id up to N.
 * Single-writer fields: `submitted` is written by DxgkDdiSubmitCommand (DISPATCH_LEVEL), `completed` by the completion path; both are aligned
 * 32-bit volatile accesses. The completion source is agx_compl below (A10-COMPL): its PROVEN half (the stamp compare and step) is code, and the
 * two UNRESOLVED links (G-3 U1 who fills the record's stamp descriptor, G-3 U2 which stamp index a submission owns; design U-4) are named
 * refusals. Nothing in the WDDM glue calls agx_compl yet (DxgkDdiSubmitCommand is a stub and agx_submit_dm refuses dm-record), so CurrentFence
 * stays 0 and a real SubmitCommand can never look complete (dxgkrnl then times out, which is the fail-closed outcome). Barrier order (host-guarded
 * by agx_submit_host_dmb_hook, final-review-5 L-4): submit and complete put the dmb before their store, current puts it after its load. */
struct agx_dmafence {
    uint32_t submitted; /* last SubmissionFenceId handed to the firmware, 0 = none */
    uint32_t completed; /* last completed SubmissionFenceId, 0 = none */
};
/* NULL or an id that is 0 or not after `submitted` -> AGX_EINVAL, nothing changed. Else submitted = id. */
agx_status agx_dmafence_submit(struct agx_dmafence *f, uint32_t id);
/* NULL, id 0, an id not after `completed`, or after `submitted` -> AGX_EINVAL, nothing changed. Else completed = id (release order). */
agx_status agx_dmafence_complete(struct agx_dmafence *f, uint32_t id);
/* completed, for DxgkDdiQueryCurrentFence (acquire order); 0 for NULL */
uint32_t agx_dmafence_current(const struct agx_dmafence *f);

/* ---- Completion source of DataMaster work (A10-COMPL; G-3 =, design U-4) ----
 * PROVEN (G-3 sec 3-4, analyses re-read for this task):
 *  - completion test, IOGPUEventMachine::testStamp kext code: (int)requested - (int)completed < 1, on the unmasked u32 words (the
 *    IOGPUFamily notes' low-byte mask is not in the static analysis, G-3 U7; this code follows the static analysis);
 *  - value step, AGXEventMachine::writeStamp kext code: a new value for an index must be the previous one + 0x100 (the kext panics
 *    "Stamps must always increment monotonically" otherwise);
 *  - index space 0..127: IOGPUEventMachine::init <kext address> caps the stamp count at 128, and the
 *    type-1 mask is 128 bits (agx_fwring.h);
 *  - the firmware's side (vendor function:219-228, bfb0:337, :1453, :1471): it reads the stamp descriptor D = type-1 record + 0x2140,
 *    stores the u32 D+0x10 to the address at D+0x00, sets mask bit D+0x14, then posts one type-1 entry; so the stored word is exactly the
 *    descriptor's value, and the type-1 bit is a wake-up hint posted after the store (G-3 4.3).
 * Driver policy (no Apple fact): one FIFO of {fence id, stamp index, value} in submission order; agx_compl_poll completes the longest reached
 * prefix (completing id N completes every id before it, so a later reached entry waits for an earlier one); the first value of an idle index is
 * its completed word + 0x100 (idle means requested = completed); a word after every value handed out for its index is a protocol error that
 * stops the source; the poll compares the words on every call and does not need the type-1 hint.
 * UNRESOLVED, each a named refusal:
 *  - stamp-word (G-3 U1 and 3: forceCompleteStamp writes a host u32 array, INFERRED to be what the descriptor pointers name): where the 128
 *    completed words live for the firmware and in which address space D+0x00 names them. agx_compl_init(c, NULL) is the production state, and
 *    agx_compl_record then refuses. Question: the host writer of R+0x2140 (U1) and the address space of that pointer.
 *  - stamp-index (G-3 U2, INFERRED s = kick queue q = channel+0x18, reserveStampIndex kext code): which index a submission owns.
 *    agx_compl_stamp_index always refuses. Question: R+0x2154, kick +0x18 and channel+0x18 on one DataMaster submit (Q-AG3-2), or AU5's Q4.
 *  - stamp-desc (G-3 U1): who writes D (+0x00 pointer, +0x10 value, +0x14 index) and which values go into D+0x18 (list slot 0..31) and D+0x1c
 *    (OR-ed into a firmware mask). agx_stamp_desc_write always refuses and writes nothing.
 * Context: agx_compl_record runs where the fence is submitted (DxgkDdiSubmitCommand, DISPATCH_LEVEL), before the kick; agx_compl_poll runs in the
 * one poll DPC (the only writer of `head` and of the fence's `completed`). Single producer, single consumer: the producer publishes `tail` after
 * the entry (dmb), the consumer reads `tail` then the entry (dmb), and publishes `head` after it has read the entries. A record may land
 * between the poll's `tail` read and its word reads, and the firmware may already have stored its value; so before the poll calls a word a
 * protocol error it re-reads `tail` after the word (final-review-7 M-1) and judges the word against every value handed out until then.
 * No withdraw (final-review-7 L-2, driver policy): an entry recorded and then never kicked (the descriptor write or the kick failed) is never
 * completed and blocks every later entry until agx_compl_init (fail closed, no false completion), so the caller orders every refusable step
 * (stamp index, descriptor, kick pre-checks) before agx_compl_record. A stopped source refuses new records (AGX_EIO, "stopped"). */
#define AGX_STAMP_COUNT 128u      /* [PROVEN] IOGPUEventMachine::init cap; 128-bit type-1 mask */
#define AGX_STAMP_STEP 0x100u     /* [PROVEN] writeStamp kext code */
#define AGX_COMPL_DEPTH 64u       /* driver choice: submissions in flight; far below the 2^23 steps the signed compare allows per index */
#define AGX_DM_REC1_STAMP_DESC 0x2140u /* [PROVEN] bfb0:337, D = type-1 record (0x2240 bytes) + 0x2140 */
#define AGX_STAMP_DESC_PTR 0x00u   /* u64, address the firmware stores the value to  [PROVEN FUN_18a14:219, :228] */
#define AGX_STAMP_DESC_VALUE 0x10u /* u32  [PROVEN FUN_18a14:221] */
#define AGX_STAMP_DESC_INDEX 0x14u /* u32, mask bit; no firmware bound below 128 (G-3 U4)  [PROVEN FUN_18a14:222, :226] */
#define AGX_STAMP_DESC_SLOT 0x18u  /* u32, timestamp-queue list slot, & 0x1f  [PROVEN bfb0:1453-1468]; host value UNRESOLVED */
#define AGX_STAMP_DESC_MASK 0x1cu  /* u32, OR-ed into the queue's +0x20 word  [PROVEN bfb0:1471]; meaning and host value UNRESOLVED */

/* [PROVEN] testStamp: the requested value is reached by the completed word */
_Bool agx_stamp_reached(uint32_t requested, uint32_t completed);
/* [PROVEN] writeStamp: next == prev + 0x100 (mod 2^32) */
_Bool agx_stamp_step_ok(uint32_t prev, uint32_t next);

struct agx_stamp_desc {
    uint64_t ptr;
    uint32_t value, index, slot, mask;
};
/* Read the descriptor of a type-1 DataMaster record (rec1 = record base, at least 0x2160 bytes; unaligned-safe copy) as the firmware reads it.
 * Pure: no write. Used by the host model of the firmware; the driver has no record to read until dm-record (U-4) is resolved. */
void agx_stamp_desc_read(const void *rec1, struct agx_stamp_desc *out);
/* UNRESOLVED stamp-desc (G-3 U1): always AGX_EUNRESOLVED, logged, rec1 untouched. */
agx_status agx_stamp_desc_write(agx_os *os, void *rec1, uint64_t word_ptr, uint32_t value, uint32_t index);
/* UNRESOLVED stamp-index (G-3 U2): always AGX_EUNRESOLVED, logged, *index untouched. */
agx_status agx_compl_stamp_index(agx_os *os, unsigned dm_ring, uint32_t *index);

struct agx_compl_entry {
    uint32_t fence_id; /* SubmissionFenceId */
    uint32_t index;    /* stamp index 0..127 */
    uint32_t value;    /* the value the firmware stores into words[index] when this submission completes */
};
struct agx_compl {
    const volatile uint32_t *words;           /* AGX_STAMP_COUNT completed-stamp words; NULL = no source (stamp-word) */
    uint32_t requested[AGX_STAMP_COUNT];      /* last value handed out per index; written only by agx_compl_record */
    uint32_t req_valid[AGX_STAMP_COUNT / 32]; /* bit s: requested[s] holds a value */
    struct agx_compl_entry q[AGX_COMPL_DEPTH];
    uint32_t head, tail;                      /* free-running; head written only by agx_compl_poll, tail only by agx_compl_record */
    _Bool stopped;                            /* protocol error seen; nothing completes until agx_compl_init */
    uint32_t proto_err;
};
/* Zero *c and set words (NULL in production until stamp-word is resolved). */
void agx_compl_init(struct agx_compl *c, const volatile uint32_t *words);
/* Before the kick of submission fence_id on stamp index `index`: NULL c/f/value or index >= 128 -> AGX_EINVAL; words NULL -> AGX_EUNRESOLVED
 * "stamp-word" (logged); source stopped -> AGX_EIO "stopped" (logged, final-review-7 L-2); AGX_COMPL_DEPTH entries pending -> AGX_EAGAIN;
 * agx_dmafence_submit's refusal -> its status. Every refusal changes nothing. Else *value = (index has a value ? requested[index] : words[index]) + 0x100, requested[index] = *value, the fence is submitted and
 * the entry is queued; the caller puts *value into the descriptor (stamp-desc) before the kick. */
agx_status agx_compl_record(struct agx_compl *c, struct agx_dmafence *f, agx_os *os, uint32_t fence_id, uint32_t index, uint32_t *value);
/* Poll DPC: NULL c/f -> AGX_EINVAL. stopped -> AGX_EIO. Nothing pending -> AGX_OK, *done = 0 (no word read). words NULL -> AGX_EUNRESOLVED.
 * Else walk the FIFO from the oldest entry of the `tail` snapshot: a word after the newest value queued for its index, also after `tail` is
 * re-read following that word read (final-review-7 M-1), stops the source (proto_err++, logged, AGX_EIO, nothing completed); an entry whose value is not reached ends the walk; the reached prefix is completed with one
 * agx_dmafence_complete of its last id, and if the fence refuses that id (a fence reset without agx_compl_init) the source stops the same
 * way with nothing released. *done (may be NULL) = entries completed. */
agx_status agx_compl_poll(struct agx_compl *c, struct agx_dmafence *f, agx_os *os, uint32_t *done);
/* DataMaster submission: AGX_EUNRESOLVED "dm-record" (design U-4, the work records the entry points at are undocumented for G17X);
 * no ring write, no kick, logged. */
agx_status agx_submit_dm(agx_dev *dev, unsigned ring, const agx_dm_entry *e);

#endif
