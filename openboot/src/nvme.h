/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#ifndef NVME_H
#define NVME_H

#include "dbg/dbg_config.h"
#include "types.h"
#include "nvme_serr.h"

/* Printed once, first NVMe line of every boot, from openboot_main right after lifeline_log_init (its only call site): "nvme: build NO_WRITE=1" or
   "nvme: build WRITE-CAPABLE profile=release" (OB_PROFILE=release). A gate run without the first form is void. */
void nvme_build_banner(void);
#ifdef OB_RELEASE_PROFILE
extern const char ob_keyset_name[]; /* src/ob_profile.c, the OB_KEYSET text */
extern const char ob_lab_hold_marker[]; /* src/ob_profile.c, `ob-lab-hold: <0|1>` */
extern const char ob_release_marker[]; /* src/ob_profile.c, linked only into OB_PROFILE=release */
#endif

/* The 128-byte NVMMU command record, one per tag (design F15); only the fields below are ever written. */
struct nvme_tcb {
    u8 opcode;
    u8 dma_flags; /* bit0 DMA from the device (read), bit1 DMA to the device (write) */
    u8 slot_id;
    u8 unk0;
    u32 len;
    u64 unk1[2];
    u64 prp1;
    u64 prp2;
    u64 unk2[2];
    u8 aes_iv[8];
    u8 _aes_unk[64];
};


#define NVMMU_TCB_DMA_FROM_DEVICE (1u << 0)
#define NVMMU_TCB_DMA_TO_DEVICE   (1u << 1)

struct nvme_sqe;
struct nvme_cqe;
struct nvme_med_hw;

/* Pure (nvme_tcb.c, host-tested): the TCB nvme_exec_command always filled, now for any tag. len is the NVMe length field of the SQE (cdw12,
 * 0-based blocks, as Linux copies rw.length), not the byte count; bytes is not used by the hardware record. */
void nvme_tcb_fill(struct nvme_tcb *tcb, u32 tag, const struct nvme_sqe *sqe, u32 bytes, bool to_device);

/* EL2 back end of the mediator for hardware tags 2..33 (the register writes of nvme_exec_command, split in two). The caller issues no tag 0
 * command while a hardware tag is in flight: both read the one IO CQ. In an NVME_NO_WRITE build every opcode but READ and every to_device
 * command is refused before any register write (false returned, "nvme: hw refused opcode 0x<x>" once for the opcode filter).
 * Caller contract (any core may call): nvme_hw_submit, nvme_hw_reap and nvme_hw_rtkit_drain each run under one spinlock (nvme.c, nvme_hw_lock),
 * so the CQ head, phase and doorbell, the RTKit mailbox and the counters are never touched by two cores at once. One call is atomic; the
 * sequence reap -> free the tag -> submit is the caller's to serialise (the mediator holds its own lock across it). The lock spins with wfe, so a
 * masked EL2 trap path may call these; nothing inside waits on another core except the lock. nvme_exec_command, nvme_read and nvme_poll_syslog
 * do not take it and share the CQ head and the mailbox: the caller keeps them apart from these calls. */
bool nvme_hw_submit(void *ctx, u32 hwtag, const struct nvme_sqe *sqe, u32 bytes, bool to_device);
/* Commands nvme_hw_submit refused (NO_WRITE policy or opcode filter); `monitor nvme` prints it as "nvme-hw: refused=<n>". */
u32 nvme_hw_refused(void);
/* The next IO CQE if its phase matches, with TCB_INVAL + TCB_STAT, the head and the IO CQ doorbell done. A failed TCB_STAT only counts. */
bool nvme_hw_reap(void *ctx, struct nvme_cqe *cqe);
/* One rtkit_recv (the syslog and crashlog traffic nvme.c handles while it polls); the call that handles a crash report latches nvme_hw_crashed. */
void nvme_hw_rtkit_drain(void);
bool nvme_hw_crashed(void);
/* Forensics for an absorbed SError (nvme_serr.h): a copy of the access trace and the PMGR power-state words read now (PMGR is always on; nothing prints). */
void nvme_hw_trace_get(struct nvme_hw_trace *t, u32 ps_now[2]);
/* True from the launch on (el2_nvme_med_prepare): neither nvme_hw_* nor the RTKit receive path prints any more; a crash only latches nvme_hw_crashed. */
void nvme_hw_set_quiet(bool quiet);
u32 nvme_hw_inval_failed(void);
const struct nvme_med_hw *nvme_hw_ops(void);

/* Pure (nvme_tcb.c, host-tested): the opcodes nvme_hw_submit lets through. An NVME_NO_WRITE build: READ only. A write build: READ, WRITE, FLUSH
 * (no Dataset Management, Write Zeroes, Write Uncorrectable or anything else). nvme_hw_submit refuses every other opcode before any write. */
bool nvme_hw_opcode_ok(u32 opcode);

#include "nvme_tagpool.h" /* the FIFO free list of hardware tag slots (nvme_tcb.c) */

/* The NVMMU tag invalidation registers (offsets from the NVMe base). TCB_STAT is 0x28120, the next 8-byte slot after TCB_INVAL, as the Linux
 * apple-nvme driver reads it (apple.c APPLE_NVMMU_TCB_STAT); this file read 0x29120 (copied from m1n1) until 's precheck. */
#define NVMMU_TCB_INVAL 0x28118
#define NVMMU_TCB_STAT  0x28120

/* Register access for nvme_tcb_inval: the hardware (nvme.c) or a fake NVMMU (host test). */
struct nvme_reg_io {
    void *ctx;
    void (*w32)(void *ctx, u32 off, u32 v);
    u32 (*r32)(void *ctx, u32 off);
};
/* Pure (nvme_tcb.c): TCB_INVAL = tag, then one TCB_STAT read; true when STAT is 0. Exactly the write and read the reap path always did. */
bool nvme_tcb_inval(const struct nvme_reg_io *io, u32 tag);

/* Pure: the CQ walk of nvme_hw_reap. peek copies ring[head] to out when its phase bit equals phase; advance moves head and flips phase at size. */
bool nvme_cq_peek(const struct nvme_cqe *ring, u32 head, u32 phase, struct nvme_cqe *out);
void nvme_cq_advance(u32 *head, u32 *phase, u32 size);

bool nvme_init(void);
bool nvme_was_touched(void);
void nvme_shutdown(void);
#define NVME_RELEASE_ATTACH 0u
#define NVME_RELEASE_QUIESCE 1u
bool nvme_release_light(u32 form); /* defined in NVME_HANDOFF_PROBE and ANS_NATIVE images only (nvme.c): queues deleted, CC.EN clear, then the form's RTKit step; false: a step failed (the state is released anyway) */

#ifndef NVME_NO_WRITE
bool nvme_flush(u32 nsid);
#endif
bool nvme_read(u32 nsid, u64 lba, void *buffer);
#ifndef NVME_NO_WRITE
bool nvme_write(u32 nsid, u64 lba, void *buffer);
#endif
bool nvme_identify_ns(u32 nsid, void *buffer);
/* Identify CNS 0x02 (active namespace ID list, ids above 0): one admin command, no I/O; buffer is a 4 KiB aligned page of 1024 little endian NSIDs. */
bool nvme_identify_ctrl(void *buffer); /* CNS 1: Identify Controller (admin read, no I/O) */
bool nvme_is_initialized(void);

/* Prints "nvme: write path compiled out" once per boot in an NVME_NO_WRITE build; nothing otherwise. */
#ifdef NVME_NO_WRITE
void nvme_note_no_write(void);
#else
static inline void nvme_note_no_write(void)
{
}
#endif

#endif
