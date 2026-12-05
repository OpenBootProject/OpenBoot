/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obans core: SCSI to NVMe over vANS (include/vans_regs.h), independent of Storport. The glue gives MMIO, memory and a delay;
 * the core translates requests, builds PRPs, keeps the tags and the guest IO queue, and refuses every write in a default build.
 * Completion is found by obans_isr (the glue calls it from the level SPI's HwInterrupt) and by obans_poll (the glue's watchdog tick, dump mode, admin waits); nothing here depends on the SPI arriving. */
#ifndef OBANS_H
#define OBANS_H

#include "obans_os.h"
#include "vans_regs.h"
#ifdef OBANS_NATIVE /* the native transport (obans_native.c, ans_rtkit.c): the real ANS, no mediator; include/ans_native.h */
#include "ans_native.h"
#endif

#define OBANS_MAX_TAGS 256u /* tag t is bit t % 64 of word t / 64 of a tag mask (OBANS_MASK_WORDS u64); the depth in use is info.tags (the vANS mediator: at most OBANS_VANS_MAX_TAGS, the native ANS: at most ANSN_MAX_HW_TAGS) */
#define OBANS_MASK_WORDS (OBANS_MAX_TAGS / 64u)
#define OBANS_M_TEST(m, t) ((((m)[(t) >> 6]) >> ((t) & 63u)) & 1u)
#define OBANS_M_SET(m, t) ((void)((m)[(t) >> 6] |= 1ull << ((t) & 63u)))
#define OBANS_M_CLR(m, t) ((void)((m)[(t) >> 6] &= ~(1ull << ((t) & 63u))))
#define OBANS_VANS_MAX_TAGS 32u
#define OBANS_WRITE_SPLIT_TAGS 128u /* above this many tags a WRITE only takes the lower half of the tag space (obans_tag_get_below): macOS caps the writes in flight at half of its 252 requests (AppleNVMeRequestPoolTagReserve: 126) */

struct obans_os {
    void *ctx;
    u32 (*rd32)(void *, u32 off);
    void (*wr32)(void *, u32 off, u32 v);
    u64 (*rd64)(void *, u32 off);
    void (*wr64)(void *, u32 off, u64 v);
    void (*stall_us)(void *, u32 us);
};
struct obans_buf {
    u8 *va;
    u64 pa;
    u32 len;
};
struct obans_mem { /* uncached extension, carved by the glue; every buffer starts on a 4 KiB page */
    struct obans_buf asq, acq, iosq, iocq, ident, prp[OBANS_MAX_TAGS], bounce;
#ifdef OBANS_NATIVE
    /* native: asq, acq, iosq, iocq hold ANSN_QUEUE_ENTRIES slots and, like the three below, start on a 16 KiB boundary (ANSN_ALIGN) */
    struct obans_buf atcb, iotcb; /* the NVMMU TCB arrays of the admin and the IO queue: ANSN_QUEUE_ENTRIES * ANSN_TCB_BYTES each */
    struct obans_buf rtkpool;     /* the coprocessor's syslog, crashlog and ioreport buffers are cut from here, 16 KiB aligned, and allowed in the SART */
#endif
};
#ifdef OBANS_NATIVE
struct ans_io { /* register access by region (enum ansn_region); 64-bit accesses are used on the ASC mailbox only */
    void *ctx;
    u32 (*rd32)(void *, u32 region, u32 off);
    void (*wr32)(void *, u32 region, u32 off, u32 v);
    u64 (*rd64)(void *, u32 region, u32 off);
    void (*wr64)(void *, u32 region, u32 off, u64 v);
    void (*stall_us)(void *, u32 us);
    void (*irq_block)(void *);   /* unused since 1.0.0.7: the bring-up holds no lock (a->up is false meanwhile) */
    void (*irq_unblock)(void *);
    u64 (*now_us)(void *);       /* optional monotonic clock: waits end by real time as well as by their step count */
};
#define ANS_RTK_BUFS 3u /* crashlog, syslog, ioreport */
struct ans_rtkit { /* private to ans_rtkit.c */
    u32 iop_power, ap_power;
    bool up, crashed;
    u32 sart_protected;         /* bit i: SART entry i was set when this owner started: never touched */
    u32 sart_ours;              /* bit i: SART entry i is one of our buffers */
    struct obans_buf buf[ANS_RTK_BUFS];
    u32 pool_used;
    u32 n_rx, n_syslog, n_unknown; /* messages received, syslog lines acked, messages nothing handled */
    u32 why;                    /* the step that failed (enum ans_rtk_why), 0 none */
};
enum ans_rtk_why { ANS_RTK_OK, ANS_RTK_SEND, ANS_RTK_NO_HELLO, ANS_RTK_VERSION, ANS_RTK_EPMAP, ANS_RTK_BUFFER, ANS_RTK_POWER, ANS_RTK_CRASH, ANS_RTK_SART };
#endif
struct obans_sg {
    u64 pa;
    u32 len;
};
struct obans_req {
    const u8 *cdb;
    u32 cdb_len;
    const struct obans_sg *sg;
    u32 n_sg;
    u32 bytes; /* in: the data buffer size; out, for a request answered by the driver: the bytes answered */
    bool data_in;
    u8 *sense; /* fixed format, 18 bytes (less if sense_cap is smaller), written with every CHECK CONDITION */
    u32 sense_cap;
    u8 *buf_va; /* the buffer, virtually contiguous and bytes long: the answer of a driver-answered command, the bounce copy of a READ or WRITE */
};
enum obans_rc { OBANS_DONE, OBANS_SUBMITTED, OBANS_BUSY, OBANS_ERR, OBANS_LOCKED /* obans_scsi_prepare only: needs the lock, call obans_scsi */ };

#define OBANS_SC_GOOD 0x00u
#define OBANS_SC_CHECK 0x02u
#define OBANS_SC_BUSY 0x08u

enum obans_tag_state { OBANS_T_FREE, OBANS_T_SUBMITTED, OBANS_T_DONE, OBANS_T_ABORTED, OBANS_T_PREPARED /* built by obans_scsi_prepare, no doorbell yet */ };

struct obans_tag {
    u8 state, bounced, data_in, wr; /* wr: an NVMe WRITE (not a FLUSH): counted in n_wr_flight */
    u16 sf; /* NVMe status field of the completion: SCT << 8 | SC */
    u32 bytes;
    u8 *buf_va;
};

struct obans { /* the fields are private to win/storage/obans/core */
    struct obans_os os;
    struct obans_mem mem;
    struct vans_info inf;
    u32 tags, admin_depth, to_us; /* the guest depth (info.tags), the admin depth, the CAP.TO budget */
    u32 acq_head, iocq_head;
    bool acq_phase, iocq_phase, up;
    u64 used[OBANS_MASK_WORDS];       /* bit t: tag t is not free (submitted, done or aborted) */
    u64 unreported[OBANS_MASK_WORDS]; /* bit t: an aborted tag the next obans_isr reports */
    int bounce_tag; /* the tag that owns the bounce buffer, -1 */
    bool bounce_quar; /* a reset aborted the owner: its hardware command may still write the bounce buffer, nobody may reuse it until obans_bounce_release */
    struct obans_tag t[OBANS_MAX_TAGS];
    u32 n_bounce, n_oow, n_spurious; /* bounced requests (also written to VANS_GSTAT_BOUNCE), refused out-of-window WRITEs, completions no tag owned */
#ifdef OBANS_NATIVE
    struct ans_io io;
    struct ansn_info ninf;
    struct ans_rtkit rtk;
    u32 n_inval_bad; /* TCB_STAT was not 0 after a TCB_INVAL and its poll: that command was failed */
    u32 n_clamp;     /* bring-ups that cut the queue depth to CAP.MQES + 1 */
    u32 n_cap;       /* loops that ended by their cap (a wait over, a TCB_STAT poll out) */
    u32 qe;          /* the queue depth told to the ANS (SQ, CQ and TCB entries in use, at most ANSN_QUEUE_ENTRIES): 64 up to 62 tags, ANSN_QUEUE_MACOS (254) above, cut to CAP.MQES + 1 */
    u32 admin_fail;  /* a start that failed in an admin command: step << 24 | why << 16 | NVMe status (obans_native.c ADM_*; 0: none). The glue writes it to gstat word 5 */
    u32 n_flight, n_wr_flight;   /* commands and WRITEs handed to the controller (doorbell) and not yet taken from the CQ, under the glue's lock like every SUBMITTED transition */
    u32 hw_flight, hw_wr_flight; /* their high-water marks since the start (gstat word 18: commands | WRITEs << 16) */
    bool irq_masked; /* INTMS was written and INTMC not yet (under the glue's interrupt lock) */
#endif
};

/* Locking contract: the core has no lock and no globals. Every entry point (obans_scsi, obans_isr, obans_poll, obans_complete, obans_reset,
 * obans_bounce_release; obans_poll including its CSTS read) shares used, t[], the IO SQ slot, the IO CQ head and phase, and the bounce buffer, so the glue
 * must run all of them under ONE spinlock (obans_isr has a single consumer: two concurrent calls would consume the same CQE and ring the IOCQ doorbell
 * twice). obans_start and obans_reset can wait up to CAP.TO (20 s) in stall_us: they must not run under that I/O lock at DISPATCH_LEVEL; the glue runs
 * them from its reset path, serialised against the entry points above by whatever stops new requests (Storport's reset serialisation), not by the I/O lock.
 *
 * Bounce quarantine: the mediator orphans the hardware commands at CC.EN 0 and nothing in the guest-visible state says when they finish. A bounced request that a
 * reset aborted keeps the bounce buffer in quarantine after it is completed with BUSY: bounced requests get OBANS_BUSY until the glue calls obans_bounce_release,
 * which it must do only at a quiet point (e.g. CAP.TO after the reset, the time the hardware needs to finish or fail any command). The core holds no direct request; the glue keeps the SRB of an aborted direct READ until the same point (obans_gate.h). */

/* polled admin bring-up: CC off, admin queues, CC on, INTMS, Identify NS 1, Create IO CQ (IEN), Create IO SQ, INTMC. 0 or -reason:
 * -1 info magic/version/admin depth/mdts wrong (mdts 0, above 2 MiB - 4 KiB or not a multiple of lba_bytes), -2 tags outside 2..32 or above CAP.MQES + 1, -3 lba_bytes not 512/4096, -4 RDY timeout (CAP.TO) or CFS,
 * -5 Identify NS or a queue create failed, -6 a buffer of mem is missing, short or not page aligned (a glue error) */
int obans_start(struct obans *a, const struct obans_os *os, const struct obans_mem *mem);
enum obans_rc obans_scsi(struct obans *a, struct obans_req *r, u32 *tag, u8 *scsi_status); /* translate; submit or answer */
u32 obans_isr(struct obans *a, u64 done[OBANS_MASK_WORDS]);  /* consume new CQEs, write the IOCQ head once per batch (so the line falls), return the count; 0 and no doorbell when the CQ is empty; bit t of done[] = tag t (an aborted tag is reported once) */
int obans_complete(struct obans *a, u32 tag, u8 *scsi_status, u8 *sense, u32 sense_cap); /* NVMe status -> SCSI, frees the tag; sense bytes written, -1: not completable */
int obans_reset(struct obans *a);             /* vANS reset: CC.EN 0, wait !RDY, full bring-up; tags in flight complete with BUSY, once */
bool obans_guard_write(const struct vans_info *inf, u64 lba, u32 blocks); /* B6, mirror of med_guard_write */
/* the same with a second window (the native info page's win2; 0/0 none): the write must lie wholly inside one of them */
bool obans_guard_write2(const struct vans_info *inf, u64 w2_first, u64 w2_last, u64 lba, u32 blocks);
/* a WRITE that touches only the GPT (LBA 0-5 or the backup array and header) outside the window: true only when the info page says GPT_FORWARD; EL2 still decides */
bool obans_gpt_forward(const struct vans_info *inf, u64 lba, u32 blocks);
bool obans_bounce_quarantined(const struct obans *a);
void obans_bounce_release(struct obans *a); /* the glue's quiet point after a reset: the bounce buffer may be used again */
u32 obans_orphan_mask(struct obans *a);      /* VANS_ORPHAN_MASK: bit h = the mediator still holds an orphaned hardware command on slot h; 0 = every aborted command is reaped */
u32 obans_poll(struct obans *a, u64 done[OBANS_MASK_WORDS]); /* dump mode and admin waits: read CSTS (an EL2 exit runs the mediator's walk), then obans_isr */

#ifdef OBANS_NATIVE
/* The native transport. obans_start does not exist in this build; the entry points above keep their meaning, with these differences: obans_reset is the ATTACH
 * form (CC.EN 0, the NVMe bring-up again under the RTKit session that is up; a controller reset ends every command, so nothing is orphaned and
 * obans_orphan_mask is 0); obans_poll reads no register before it looks at the CQ.
 * obans_native_start: info is the caller's copy of the info page. RTKit start (HELLO, endpoint map, buffers through the SART, power ON), BOOT_STATUS, linear SQ,
 * NVMMU, admin queue, CC.EN, Create IO CQ (IEN when ANSN_F_IRQ) and SQ, the IOQ registers, Identify NS 1. 0 or -reason: -1 info magic/version/geometry,
 * -2 hw_tags outside 2..ANSN_MAX_HW_TAGS (252), -3 lba_bytes, -4 RDY timeout, -5 an admin command failed or Identify disagrees with the info page, -6 a buffer of mem is missing,
 * short or misaligned, -7 RTKit did not start (a->rtk.why), -8 BOOT_STATUS, -9 sart_version is not 4 or queue_entries is not ANSN_QUEUE_ENTRIES. */
int obans_native_start(struct obans *a, const struct ans_io *io, const struct obans_mem *mem, const struct ansn_info *info);
/* The ATTACH form for an instance that did not start the session: the crash-dump copy of the driver runs after a bugcheck, when the RTKit session of the
 * dead instance is still up and no handshake is possible. No RTKit message is sent and no SART entry touched; the NVMe side is brought up again (CC.EN 0
 * first, which ends whatever was in flight). The coprocessor's buffers stay the dead instance's memory. Same return values, never -7. */
int obans_native_attach(struct obans *a, const struct ans_io *io, const struct obans_mem *mem, const struct ansn_info *info);
#define OBANS_REL_QUIESCE 0u /* owner to owner: queues deleted, CC.EN 0, RTKit AP and IOP power QUIESCED, our SART entries removed */
#define OBANS_REL_STOP 2u    /* the driver's stop: queues deleted, CC.SHN normal and SHST done, CC.EN 0, RTKit QUIESCED (the ASC keeps running: the driver cannot reset it, so a later start must find it answering); SART entries removed */
#define OBANS_REL_FULL 1u    /* shutdown: queues deleted, CC.SHN normal and SHST done, CC.EN 0, RTKit power SLEEP, the ASC CPU stopped, SART entries removed */
int obans_release(struct obans *a, u32 form); /* 0, or -4 / -5 / -7 for the step that did not answer; the core is down afterwards either way */
/* the RTKit mailbox: every message waiting is handled (syslog lines acked, buffer requests served). The glue calls it every 10 ms under the I/O lock.
 * false: the coprocessor crashed; the core is down (obans_scsi answers BUSY) and only a machine reset brings the disk back. */
bool obans_service(struct obans *a);
/* The two-step submit (the lock of the contract above is then held for one doorbell write per request, as Linux's apple-nvme holds its lock: a doorbell
 * between a completion's TCB invalidation and its CQ head write loses interrupts on this controller, so the doorbell and obans_isr stay under one lock).
 * obans_scsi_prepare is obans_scsi without the doorbell, and it may run with NO lock, on several processors at once: it takes a tag atomically
 * (OBANS_CAS64) and writes only that tag's own SQ slot, TCB, PRP page and t[] entry. A request it answers itself is OBANS_DONE as from obans_scsi; one
 * that needs the bounce buffer is OBANS_LOCKED and nothing was taken: the glue calls obans_scsi under the lock instead. After OBANS_SUBMITTED the tag is
 * PREPARED and invisible to the controller until obans_kick(tag), under the lock, makes it SUBMITTED and writes the doorbell. The glue records whose
 * request the tag is before the kick. A reset must not run between the two steps (the glue's gate counts the submitter in from before the prepare to
 * after the kick). The build must define the OBANS_*32 operations as atomic. */
enum obans_rc obans_scsi_prepare(struct obans *a, struct obans_req *r, u32 *tag, u8 *scsi_status);
void obans_kick(struct obans *a, u32 tag);
u32 obans_reap(struct obans *a, u64 done[OBANS_MASK_WORDS], u32 max); /* obans_isr for at most max entries, one lap */
void obans_irq_mask(struct obans *a);   /* INTMS = 1 */
void obans_irq_unmask(struct obans *a); /* INTMC = 1 when masked */
bool obans_cq_peek(const struct obans *a); /* no lock: the next CQ entry looks new (a hint: head and phase may be stale); the glue then takes the lock and calls obans_isr/obans_poll */

/* ans_rtkit.c, private to the core */
int ans_rtk_start(struct obans *a);       /* 0 or -7 with a->rtk.why */
void ans_rtk_attach(struct obans *a);     /* a session someone else started is taken as up; nothing is sent, no SART entry is ours */
int ans_rtk_power_down(struct obans *a, u32 state, u32 wait_us); /* AP then IOP power to ANSN_PWR_QUIESCED or ANSN_PWR_SLEEP (then the CPU stops); 0 or -7 */
bool ans_rtk_poll(struct obans *a);       /* false: crashed */
void ans_rtk_drop_buffers(struct obans *a); /* our SART entries removed, the pool empty */
#endif

/* core-private, shared by the files of the core */
void obans_sense(u8 *sense, u32 cap, u8 key, u8 asc, u8 ascq); /* fixed format; returns nothing, writes min(cap, 18) bytes */
int obans_tag_get(struct obans *a);        /* lowest free tag, -1 when all are used */
int obans_tag_get_below(struct obans *a, u32 limit); /* lowest free tag below limit (at most a->tags), -1 when none: a WRITE above OBANS_WRITE_SPLIT_TAGS tags takes only the lower half */
void obans_tag_put(struct obans *a, u32 t);
bool obans_prp_direct_ok(const struct obans_sg *sg, u32 n_sg, u32 bytes);
/* fills list (the page of PRP entries), returns PRP1 and PRP2 for a transfer of bytes over sg (direct_ok, or one contiguous element) */
void obans_prp_fill(const struct obans_sg *sg, u32 n_sg, u32 bytes, u64 list_pa, u8 *list, u64 *prp1, u64 *prp2);
/* the NVMe READ for tag t (and, in a write build, WRITE and FLUSH): SQE into the IO SQ slot t. The vANS transport writes the doorbell with it and its
 * obans_io_kick does nothing; the native transport only fills the slot and the TCB, and obans_io_kick writes the doorbell. */
void obans_io_kick(struct obans *a, u32 t);
void obans_io_read(struct obans *a, u32 t, u64 lba, u32 blocks, u64 prp1, u64 prp2);
#if OBANS_WRITE_BUILD
void obans_io_write(struct obans *a, u32 t, u64 lba, u32 blocks, u64 prp1, u64 prp2);
void obans_io_flush(struct obans *a, u32 t);
#ifdef OBANS_RELEASE
extern const char obans_profile[]; /* "obans-profile=release", storport/obans_mode.c */
#define OBANS_PROFILE_TEXT obans_profile
#else
extern const char obans_write_gate[]; /* "obans-write-gate=<id>", storport/obans_mode.c */
#define OBANS_PROFILE_TEXT obans_write_gate
#endif
#endif
void obans_stat_bounce(struct obans *a);   /* +1 and VANS_GSTAT_BOUNCE */

#endif
