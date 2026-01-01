/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The vANS mediator: the register file a guest sees instead of the ANS NVMe coprocessor, and (later tasks) the admin emulation and
 * the IO path. Pure: no MMIO, no system registers, no globals, no print. The hardware and the guest RAM are reached only through
 * the two ops tables below. */

#ifndef NVME_MED_H
#define NVME_MED_H

#include "types.h"
#include "vans_regs.h"
#include "nvme_tagpool.h"
#include "nvme_med_ev.h"
#ifndef DBG_HOST
#include "dbg/dbg_config.h" /* NVME_NO_WRITE and the policy switches come from build/dbg_cfg.h in the firmware: the #if of MED_GPT below must see them */
#endif
#include "nvme_med_gpt.h"

struct nvme_sqe {
    u32 cdw0, nsid, cdw2, cdw3;
    u64 mptr, prp1, prp2;
    u32 cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};
struct nvme_cqe {
    u32 dw0, dw1;
    u16 sqhd, sqid, cid, status; /* status bit 0 = phase */
};
struct med_range {
    u64 base, size;
};

struct nvme_med_hw { /* real ANS in firmware, fake_ans.c in host tests */
    void *ctx;
    bool (*submit)(void *ctx, u32 hwtag, const struct nvme_sqe *sqe, u32 bytes, bool to_device); /* SQ[hwtag] + TCB + barrier + LINEAR_IOSQ_DB; false: nothing was sent */
    bool (*reap)(void *ctx, struct nvme_cqe *cqe); /* next IO CQE if phase matches: TCB_INVAL, TCB_STAT, head++, CQ doorbell */
};
struct med_overlay_ops { /* blocks that are not on the disk (staged GPT, rehearsal overlay): a guest READ shows them over the disk's bytes */
    void *ctx;
    bool (*read_blk)(void *ctx, u64 lba, u8 *out4k); /* true: out4k holds the block */
};
struct wlog_map;
struct wlog_agg;
struct med_reh;
struct nvme_med_guest {
    void *ctx;
    bool (*read)(void *ctx, u64 pa, void *buf, u32 len); /* EL2 copy; caller already checked the range */
    bool (*write)(void *ctx, u64 pa, const void *buf, u32 len);
    void (*spi)(void *ctx, bool level);
    u64 (*now_us)(void *ctx); /* optional: the clock the stamp of a doorbell is read from; without it the time of the latest nvme_med_poll */
    void (*log)(void *ctx, const char *line);      /* optional: one "nvme-wr: ..." line of a write build (the lifeline ring), no newline */
    void (*sync)(void *ctx, void *p, u32 len);     /* optional: clean and invalidate EL2 memory the hardware reads or writes (GPT commit steps) */
};
struct nvme_med_cfg {
    const struct med_range *ram;  /* guest RAM as handed to EDK2 */
    u32 n_ram;
    const struct med_range *resv; /* EL2 image, heap, shadow pages, RAM media: never a DMA target */
    u32 n_resv;
    u32 lba_bytes;
    u64 nsze;
    u64 gpt_bak_first, gpt_bak_last; /* backup GPT entry array and header LBAs from S1; 0 when S1 read no good backup */
    const u8 *idns;               /* Identify NS page cached at S1 (4096 bytes) */
    u8 *shadow;                   /* VANS_HW_TAGS pages of 4 KiB, EL2-owned: page h belongs to hardware tag slot h */
    u64 shadow_pa;
    const char *build_id;         /* first 8 chars are the Identify Controller FR; NULL or shorter: space padded */
    const struct med_overlay_ops *ov; /* NULL: none */
    struct med_gpt *gpt;          /* NVME_GPT_VALIDATE builds: the GPT staging; NULL: GPT writes are refused like any write outside the window */
    u8 *gpt_buf;                  /* EL2-owned, 4 KiB aligned, 6 pages: a GPT write is gathered here, a commit step is DMAed from or to it; never a guest DMA target (resv) */
    u64 gpt_buf_pa;
    const struct wlog_map *wmap;  /* write builds: classifies a refused write; NULL (or wagg NULL): no per-write lines */
    struct wlog_agg *wagg;
    struct med_reh *reh;          /* NVME_REHEARSAL builds: the RAM overlay every guest WRITE lands in; NULL: WRITE and FLUSH are invalid opcodes and the info page shows no window */
    u8 *reh_buf;                  /* EL2-owned, MED_MDTS_BYTES: a guest WRITE is gathered here, then enters the overlay whole or not at all; never a guest DMA target (resv) */
    struct wlog_agg *wtot;        /* rehearsal: totals per class since the launch (wagg is the 2 s window); never rolled; NULL: not kept */
};
#define MED_QD_BUCKETS 6u
struct nvme_med_stats {
    u64 rd, bytes, wr, refused, adm, bad_dma, bad_op, bad_tag, resets, late, ignored, real_ans_touch;
    u64 flush_dropped; /* write build with writes off: guest FLUSHes completed GOOD without reaching the controller */
    u64 mmio_rd, mmio_wr; /* guest register accesses of the vANS page (every size), whatever the register; info_rd: the reads inside the INFO page */
    u32 info_rd, last_rd_off, last_rd_val; /* the last guest register read: offset and the value returned */
    u64 irq_up, irq_down, cqes, head_low; /* SPI 97 rises and falls; CQEs written to the guest IO CQ; head doorbells that moved the IO CQ head with the line already low (a polled pickup: IEN clear, masked, or the line was never raised) */
    u32 inflight_max, wdog;               /* most guest tags in flight at once; the driver's watchdog finds (VANS_GSTAT_WDOG, guest-written) */
    u32 maxlat_us, bounce, dxe_wref, pause, resume, serr, serr_hw, serr_late; /* serr_late: SErrors absorbed after the first one (see nvme_med_serr_late); serr_hw: the breadcrumb (what << 16 | detail) of the hardware access the last absorbed SError is blamed on */
    /* what the guest's issue pattern looks like from here (`monitor nvme`, NVME_MED_QD_FMT): per accepted SQ doorbell the commands in flight including the new one, the time since the
     * previous doorbell; per command completed by the hardware the doorbell-to-CQE time (hardware time plus the poll that reaps it) */
    u64 db_n, db_inflight_sum, db_gap_n, db_gap_sum_us, lat_n, lat_sum_us;
    u64 db_hist[MED_QD_BUCKETS]; /* doorbells by in-flight count: 1, 2, 3-4, 5-8, 9-16, 17+ */
    u32 db_gap_min_us;           /* 0 until two doorbells were seen */
    u32 dead_why, held_n, cq_hw; /* why nvme_med_dead ran (med_ev EV_DEAD), completions held for a full guest CQ, most CQEs the guest had not consumed */
    u32 late_why[5];             /* late completions by reason (EV_LATE 1..4) */
};

struct nvme_med { /* callers allocate it; the fields are private to nvme_med*.c */
    struct nvme_med_cfg cfg;
    struct nvme_med_hw hw;
    struct nvme_med_guest g;
    struct nvme_med_stats st;
    struct vans_info info;
    u32 cc, csts, aqa;
    u64 asq, acq;
    u32 asq_depth, acq_depth, acq_tail, acq_head; /* latched at CC.EN 0->1; tail and head are ring indexes */
    bool acq_phase, spi_up, intr_masked; /* intr_masked: INTMS bit 0 */
    bool iosq_on, iocq_on, iocq_ien;              /* guest IO queue 1 (serves the SQ, the CQ) */
    u32 iosq_depth, iocq_depth, iocq_iv;
    u64 iosq, iocq;
    u32 iocq_tail;                                /* guest IO CQ write position and phase; error completions of and the walk of use them */
    bool iocq_phase;
    struct nvme_tagpool pool;                     /* the VANS_HW_TAGS hardware tag slots (slot h is hardware tag h + 2): FIFO, a freed slot rests behind every slot freed before it */
    u8 hwslot[VANS_GUEST_TAGS];                   /* the hardware slot of the sent command of guest slot t (valid while t is sent and not completed by the hardware) */
    u8 slot_of[VANS_HW_TAGS];                     /* the guest slot that owns hardware slot h (valid while h is live and not an orphan) */
    u32 inflight;                                 /* bit t: guest slot t has an accepted command that has not completed to the guest */
    u32 orphan;                                   /* bit h: hardware slot h (tag h + 2) is still owned by an orphaned command; it stays live in pool until the hardware completes it */
    u32 orphan_wr;                                /* bit h: the orphan on slot h is a WRITE or FLUSH (write builds): it may have changed the disk, a reset waits for it */
    u32 orphan_us[VANS_HW_TAGS];                  /* bit h of orphan: the low 32 bits of the clock when it was orphaned (a bound of 20 s fits) */
    u32 deferred_mask;                            /* bit t: the raw guest SQE copy of slot t waits in deferred[t] for a free hardware tag; the reap that frees one checks and submits it */
    u32 iocq_head;                                /* the guest's IO CQ head (doorbell 0x100c) */
    bool dead;                                    /* latched by nvme_med_dead: survives a guest reset, CFS stays */
    u32 done_mask;                                /* bit t: tag t completed but its CQE waits for room in the guest CQ (done_dw0[t], done_sf[t]); the tag stays in flight */
    u32 done_dw0[VANS_GUEST_TAGS];
    u16 done_sf[VANS_GUEST_TAGS];                 /* NVMe status field, CQE status bits 15:1 */
    u64 last_db_us;                               /* the time of the previous accepted SQ doorbell, 0 before the first */
    u64 now_us, submit_us[VANS_GUEST_TAGS];       /* now_us: the time of the latest nvme_med_poll; submit_us[t]: now_us when slot t reached the hardware */
    u32 gbytes[VANS_GUEST_TAGS];                  /* transfer size and opcode of the command on slot t, counted when it completes well */
    u8 gop[VANS_GUEST_TAGS];
    u64 gslba[VANS_GUEST_TAGS], gprp1[VANS_GUEST_TAGS], gprp2[VANS_GUEST_TAGS]; /* a READ's start LBA and guest PRPs, for the overlay when it completes */
    u16 gcid[VANS_GUEST_TAGS];                    /* the guest's CID of slot t, for its completion */
    struct nvme_sqe deferred[VANS_GUEST_TAGS]; /* raw, unchecked guest copies */
    bool gpt_run;                                 /* a GPT commit runs: guest slot gpt_t is held, its hardware step sits on hardware slot gpt_h */
    u8 gpt_t, gpt_h;
    struct med_gpt_step gpt_step;
    struct med_ev ev[MED_EV_N];                   /* the event ring (nvme_med_ev.h) */
    u32 ev_i, ev_stop;                            /* records written; 0 or the count at which the ring stops (set by the first anomaly) */
    u8 poll_src, poll_cpu;                        /* set by the glue before a poll or a trap: who is calling (EV_* field c) */
    char qline[56];                               /* "nvme-med: guest qcreate ..." once per reset, "" before */
    u8 admbuf[4096];                              /* Identify Controller and NS list are built here, then written to PRP1 */
};

/* pure checks of the IO path (nvme_med_io.c), exported for the obans mirror tests */
bool med_dma_ok(const struct nvme_med_cfg *c, u64 pa, u64 len); /* inside one RAM range, outside every resv range, no wrap; alignment is the caller's rule */
/* Checks the PRPs of a transfer of bytes (1..1 MiB). Returns 0 or an NVMe status (SC 0x13 offset/alignment, 0x02 outside the allow-list or too long, 0x04 the guest list
 * cannot be read). More than two pages: the guest list is copied to shadow_list (a page inside cfg->shadow) and checked entry by entry; *prp2_out is the PRP2 for the
 * hardware: 0 for one page, the guest PRP2 for two, the shadow page PA for a list. */
int med_prp_build(const struct nvme_med_cfg *c, const struct nvme_sqe *sqe, u32 bytes, bool (*rd)(void *, u64, void *, u32), void *ctx, u64 *shadow_list, u64 *prp2_out);
void med_spi_update(struct nvme_med *m);                        /* SPI level = IO CQ not empty || admin CQ not empty */
void med_io_post(struct nvme_med *m, u32 t, u32 cid, u32 sf, u32 dw0); /* guest CQE (or hold when the CQ is full) for guest tag t; sf = status field SCT << 8 | SC */
void med_io_reap(struct nvme_med *m, const struct nvme_cqe *c); /* one hardware completion of the walk */
bool med_io_sent_changes_disk(const struct nvme_med *m, u32 t); /* the sent command of guest slot t is a WRITE, a FLUSH or a GPT commit step that is not a read-back */
void med_io_tick(struct nvme_med *m, u64 now_us);               /* write builds: the 2 s write-log aggregate, the GPT staging timeout; nothing else */
void med_ev_add(struct nvme_med *m, u32 kind, u32 t, u32 hw, u32 n, u32 a, u32 b, u32 c, bool anomaly); /* one ring record; an anomaly starts the countdown to the freeze */
/* The GPT validate policy (a guest WRITE that touches a GPT LBA is staged and judged by nvme_med_gpt.c, never sent as it is) exists only in a write build that names it;
 * this is the one definition of that condition. Elsewhere there is no GPT code, and med_gpt_abort is an empty inline: no such symbol in the image. */
#if !defined(NVME_NO_WRITE) && defined(NVME_WRITE_GATE_ID) && defined(NVME_GPT_VALIDATE)
#define MED_GPT 1
void med_gpt_abort(struct nvme_med *m); /* a running GPT commit is cut short (guest reset, dead controller): the staging latches off */
#else
#define MED_GPT 0
static inline void med_gpt_abort(struct nvme_med *m)
{
    (void)m;
}
#endif
bool med_iocq_db(struct nvme_med *m, u32 head);                 /* VANS_DB_IOCQ write: guest IO CQ head; false: ignored */
bool med_io_db(struct nvme_med *m, u32 tag);                    /* VANS_LINEAR_IOSQ_DB write; false: ignored */

void nvme_med_set_window(struct nvme_med *m, bool valid, u64 first, u64 last); /* the boot window check's verdict: write build only, see nvme_med.c */
void nvme_med_init(struct nvme_med *m, const struct nvme_med_cfg *c, const struct nvme_med_hw *hw, const struct nvme_med_guest *g);
u64 nvme_med_mmio_read(struct nvme_med *m, u32 off, u32 size); /* size 4 or 8 */
void nvme_med_mmio_write(struct nvme_med *m, u32 off, u32 size, u64 val);
u32 nvme_med_poll(struct nvme_med *m, u64 now_us); /* completion walk; */
bool nvme_med_busy(const struct nvme_med *m);      /* any hardware tag in flight */
/* A guest SError (EC 0x2f) on a core whose previous exit left a breadcrumb (hw_crumb != 0: the real ANS access EL2 made in that exit): dead + counted, the
 * crumb kept in stats.serr_hw; false = not ours. Whether the access is the cause is not known: the SError is asynchronous with ISS 0. */
bool nvme_med_serr(struct nvme_med *m, u32 ec, u32 hw_crumb);
bool nvme_med_is_dead(const struct nvme_med *m);
/* A further SError (EC 0x2f) after one was already absorbed: the coprocessor faulted more than one access (a dead ANS, e.g. the 2026-11-11 first-IO crash:
 * the first was absorbed, the second one hit a core whose breadcrumb the first had been taken against and brought the hypervisor down). Absorbed and counted
 * in stats.serr_late when this core made a hardware access in its last exit (hw_crumb != 0) or the grace window after the first absorbed one is open
 * (in_grace); otherwise it is the guest's or the machine's and false. Never true before the first absorbed SError. */
bool nvme_med_serr_late(struct nvme_med *m, u32 ec, u32 hw_crumb, bool in_grace);
void nvme_med_dead(struct nvme_med *m);            /* RTKit crash: CFS=1, every guest tag completes with 0x06 Internal Error */
const struct nvme_med_stats *nvme_med_stats(const struct nvme_med *m);
const char *nvme_med_qcreate_line(const struct nvme_med *m); /* for monitor nvme */

#endif
