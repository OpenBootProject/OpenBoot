/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#ifndef NVME_S1_H
#define NVME_S1_H

#include "dbg/dbg_config.h"
#include "types.h"
#include "nvme_med_ev.h"
#include "nvme_serr.h"

/* S1 bring-up (design 4): a read-only state print, then in S1_HALT and NVME_MED builds the unchanged nvme_init, Identify NS and a
 * read-only GPT check. Raw 32-bit register reads of the handoff state iBoot leaves; nothing here writes an ANS, ASC or SART register. */
struct nvme_probe {
    u32 boot9, boot3, cpuctl, cc, csts, lsq, r13c8;
    u32 sart[16][2]; /* per entry: PADDR and SIZE in 4 KiB pages for an entry with non-zero flags, 0 0 for a free one */
};

/* Reads only, never writes: BOOT_STATUS reg9+0x1300 and reg3+0x1300, ASC_CPU_CONTROL reg0+0x44, CC reg9+0x14, CSTS reg9+0x1c,
 * reg9+0x24908, reg9+0x13c8, the 16 SART entries. False if the ADT does not name the bases (the struct is then zero). */
bool nvme_probe_read(struct nvme_probe *p);

/* The S1 record the debug core reads (`monitor nvme`): EL2 writes, the debug core reads with aligned loads. seq is a seqlock (odd
 * while EL2 writes); the address is published in the debug mailbox before any field is written. */
enum { NVME_S1_OFF, NVME_S1_PROBE, NVME_S1_UP, NVME_S1_DEAD };
enum { NVME_S1_DEAD_NONE, NVME_S1_DEAD_BOOT_STATUS, NVME_S1_DEAD_INIT, NVME_S1_DEAD_IDNS };

#define NVME_S1_GPT_LINES 12  /* the summary and up to 11 entries; the console prints every entry */
#define NVME_S1_GPT_LINE  208 /* "gpt: part 127 first=0x.. last=0x.. type= uniq= name=" with a 36 character name is 195 bytes */

/* The mediator's counters for `monitor nvme` (el2_nvme_med.c writes them at its 10 ms tick, under its own seqlock: seq is odd while it writes). on = 0
 * until el2_nvme_med_prepare ran. Plain fixed-width fields: the debug core reads this without nvme_med.h. */
/* The rehearsal's counters (el2_nvme_reh.c fills them, inside the mediator's snapshot): armed = 0 and everything else 0 outside a rehearsal image. Classes in
 * wlog_class order (PMBR PGPT-H PGPT-E BGPT-E BGPT-H WIN WIN-GAP APPLE OBLLLOG FREE); ring is the address of the text ring, ring_used its bytes so far. */
#define NVME_REH_CLASSES 10
struct nvme_reh_snap {
    u32 armed, pad;
    u64 ring, ring_used;
    u64 blocks[NVME_REH_CLASSES];
    u32 writes[NVME_REH_CLASSES];
    u32 flushes, used_pages, cap_pages, full, dropped, lines;
};

struct nvme_med_snap {
    u32 seq, on;
    u64 rd, bytes, wr, refused, adm, bad_dma, bad_op, bad_tag, resets, late, ignored, real_ans_touch, mmio_rd, mmio_wr;
    u32 info_rd, last_rd_off, last_rd_val;
    u64 irq_up, irq_down, cqes, head_low;
    u32 inflight_max, wdog;
    u64 db_n, db_inflight_sum, db_gap_n, db_gap_sum_us, lat_n, lat_sum_us, db_hist[6]; /* nvme_med_stats */
    u32 db_gap_min_us;
    u32 maxlat_us, bounce, dxe_wref, pause, resume, serr, serr_hw, hw_refused; /* serr_hw: see nvme_med_stats */
    u32 writes;       /* NVME_MED_WRITES_*: what this boot may send to the disk */
    struct nvme_serr_rec serr_rec; /* the first absorbed SError: valid = 0 until one (nvme_serr.h) */
    u64 flush_dropped; /* nvme_med_stats: guest FLUSHes completed without the controller (writes off) */
    char wdis[24];    /* NVME_MED_WRITES_OFF: the window check's reason */
    char qline[56]; /* "nvme-med: guest qcreate ..." or "" */
    u32 dead_why, held_n, cq_hw, late_why[5], flags, csts, inflight, orphan, done, deferred, iocq_tail, iocq_head, ev_i, ev_stop; /* stall forensics: flags 1 g_dead 2 crashed 4 hw-off 8 shut 16 mediator dead */
    u64 ev_ptr; /* address of the mediator's event ring (MED_EV_N records of struct med_ev), read by `monitor nvme trace` */
#ifdef NVME_MED_FAULT
    u32 fault_drop, fault_ms, fault_dropped; /* `monitor nvme drop N [ms]`: completions still to hide, for how long (0: forever), how many were hidden */
    u32 fault_pad;
#endif
    struct nvme_reh_snap reh;
};

struct nvme_status {
    u32 seq, state;
    u32 dead, probe_ok;
    struct nvme_probe probe;
    u32 idns_ok, lbads, nlbaf, flbas, noiob;
    u64 nsze, ncap;
    u8 nguid[16], eui64[8];
    u64 gpt_raw; /* address of the struct gpt_raw copy (nvme_gpt.h) EL2 keeps, 0 when none was read; `monitor nvme gpt-hex` reads it */
    u32 gpt_ok, gpt_lines, gpt_total;
    char gpt[NVME_S1_GPT_LINES][NVME_S1_GPT_LINE];
    struct nvme_med_snap med;
};

/* The console and `monitor nvme` use these formats, so the two cannot drift. Hex without leading zeros except the id fields. */
#ifdef NVME_NO_WRITE
#define NVME_BUILD_TEXT "nvme: build NO_WRITE=1" /* the boot banner (nvme_build_banner) and the first line of `monitor nvme`, printed as "%s\n" */
#else
#define NVME_BUILD_TEXT "nvme: build NO_WRITE=0 gate=" NVME_WRITE_GATE_ID
#endif
#define NVME_S1_PROBE_FMT "nvme-probe: boot9=0x%x boot3=0x%x cpuctl=0x%x cc=0x%x csts=0x%x lsq=0x%x r13c8=0x%x\n"
#define NVME_S1_SART_FMT  "nvme-probe: sart[%u]=0x%x 0x%x\n"
#define NVME_S1_IDNS_FMT                                                                                              \
    "nvme: idns nsze=0x%lx ncap=0x%lx lbads=%u nlbaf=%u flbas=%u nguid=%016lx%016lx eui64=%016lx noiob=%u\n"
#define NVME_S1_NN_FMT     "nvme: nn=%u (controller NN=%u, nsid 2 %s)\n"
#define NVME_S1_NN_BAD_FMT "nvme: nn unknown (identify controller unreadable or NN 0)\n"
#define NVME_MED_STATS_FMT "nvme-med: rd=%lu bytes=%lu wr=%lu refused=%lu adm=%lu bad_dma=%lu bad_op=%lu bad_tag=%lu resets=%lu late=%lu ignored=%lu real-ans-touch=%lu maxlat=%uus bounce=%u\n"
#define NVME_MED_WRITES_NONE 0u /* an NVME_NO_WRITE build: no write path exists */
#define NVME_MED_WRITES_ON   1u /* a write build whose boot window check passed */
#define NVME_MED_WRITES_OFF  2u /* a write build whose window check refused: read-only for this boot */
#define NVME_MED_WDIS_FMT  "nvme-med: WRITES DISABLED: window refused (%s)\n" /* the boot line and `monitor nvme` */
#define NVME_MED_FLUSH_FMT "nvme-med: flush swallowed=%lu\n"                    /* write builds only: FLUSHes answered GOOD with writes off */
#define NVME_MED_SERR_FMT  "nvme-med: serr=%u hw-off last-hw=0x%x (1 submit, 2 reap, 3 mailbox drain; low 16 bits: hardware tag)\n"
#define NVME_MED_SERRREC_FMT                                                                                                                              \
    "nvme-med: serr-rec cpu=%u crumb=0x%x last-real=0x%x op=%u tag=%u io#=%u reaped=%u drains=%u age-us op=%u submit=%u prev-submit=%u reap=%u drain=%u init=%u " \
    "ps-init=%x/%x ps-now=%x/%x (op: 1 sqe+tcb, 2 sq-db, 3 tcb-inval, 4 tcb-stat, 5 cq-db, 6 mailbox; age ffffffff = never; ps: bit 9 was clock-gated, 8 was power-gated, 7:4 actual, 28 auto)\n"
#define NVME_MED_SERRREC_ARGS(r)                                                                                                                         \
    (r).cpu, (r).crumb, (r).last_real, (r).op, (r).tag, (r).n_submit, (r).n_reap, (r).n_drain, (r).us_op, (r).us_submit, (r).us_prev_submit, (r).us_reap, \
        (r).us_drain, (r).us_init, (r).ps_init[0], (r).ps_init[1], (r).ps_now[0], (r).ps_now[1]
#define NVME_MED_DXE_FMT   "nvme-dxe: write refused=%u\n"
#define NVME_MED_PAUSE_FMT "nvme-med: pause=%u resume=%u\n"
#define NVME_MED_IRQ_FMT   "nvme-med: irq up=%lu down=%lu cqes=%lu inflight-max=%u head-low=%lu wdog=%u\n"
#define NVME_MED_QD_FMT    "nvme-med: qd doorbells=%lu inflight-avg-x100=%lu hist 1=%lu 2=%lu 3-4=%lu 5-8=%lu 9-16=%lu 17+=%lu\n"
#define NVME_MED_GAP_FMT   "nvme-med: db gap-min=%uus gap-avg=%luus db-to-cqe-avg=%luus (hw time plus the reaping poll; n=%lu)\n"
#define NVME_MED_MMIO_FMT  "nvme-med: guest mmio rd=%lu wr=%lu info-rd=%u last-rd off=0x%x val=0x%x\n"
#define NVME_REH_CLASS_NAMES {"PMBR", "PGPT-H", "PGPT-E", "BGPT-E", "BGPT-H", "WIN", "WIN-GAP", "APPLE", "OBLLLOG", "FREE"} /* as wlog_class_name */
#define NVME_REH_TAIL_FMT "flushes=%u used=%u/%u full=%u dropped=%u lines=%u\n"
#define NVME_HW_REFUSED_FMT "nvme-hw: refused=%u\n"
#define NVME_S1_APPLE_FMT "gpt: apple digest=0x%08x count=%u disk=%s\n"
#define NVME_S1_UNIQ_FMT  "gpt: uniq slot=%u %s\n"
#define NVME_S1_DEAD_FMT  "nvme-s1: dead (%s)\n"
#define NVME_S1_STATE_FMT "nvme: s1 state=%s\n"

/* `monitor nvme start` (NVME_S1_KC_START=1 builds only): the one deliberate bypass of the bringup BOOT_STATUS precheck, for
 * the KC/arex path whose iBoot leaves ANS stopped, so the halting boot dead-parks at bringup. The debug core posts
 * DBG_CMD_NVME_S1_KC_START; the parked main core (nvme_s1_halt's wfe loop, the only stage dbg_cmd_allowed admits it in)
 * re-probes the ANS registers guarded, then runs the unchanged nvme_init/Identify/GPT tail with no precheck, once per boot
 * (the latch is set before the probe, so any stop is final). The bringup gate itself is never weakened. */
#define NVME_S1_KC_REFUSED_BUILD  "nvme-kc: refused (built without NVME_S1_KC_START)\n"
#define NVME_S1_KC_REFUSED_UP     "nvme-kc: refused (s1 already up; the boot-status gate passed at bringup)\n"
#define NVME_S1_KC_REFUSED_TRIED  "nvme-kc: refused (already tried this boot; no retry)\n"
#define NVME_S1_KC_PROBE_FMT      NVME_S1_PROBE_FMT /* the fresh guarded re-probe, the same line `monitor nvme` prints */
#define NVME_S1_KC_START_FMT      "nvme-kc: start boot9=0x%x cpuctl=0x%x (BOOT_STATUS precheck deliberately bypassed)\n"
#define NVME_S1_KC_NOANS_FMT      "nvme-kc: stop (the ADT does not name the ANS registers; nothing read; no retry)\n"
#define NVME_S1_KC_FAULT_FMT      "nvme-kc: stop (guarded read fault at 0x%lx; mapping problem, not liveness; no retry)\n"
#define NVME_S1_KC_INIT_OK_FMT    "nvme-kc: init result: up (asc/sart/rtkit_boot sequence passed; HELLO and boot status ok)\n"
#define NVME_S1_KC_INIT_FAIL_FMT  "nvme-kc: init result: failed (a HELLO/boot-status timeout means the ANS firmware is not resident; nvme_init's teardown ran)\n"
#define NVME_S1_KC_IDNS_FAIL_FMT  "nvme-kc: idns result: failed (Identify NS 1 did not answer; the controller is up but the start stops here)\n"

/* NVME_KC_BOOT_START=1 (the daily KC write build): the bringup BOOT_STATUS gate lets the unchanged init/Identify/GPT tail run once on a stopped ANS,
 * but only in an image of the kernel-collection layout (its vectors are not at the image base: kmutil configure-boot without --raw, LocalPolicy arex, whose
 * iBoot may leave ANS stopped) and only when BOOT_STATUS does not say the firmware booted. A raw-layout image keeps the gate as it was. The tail sends what
 * a raw install's bringup sends: admin create/delete queue and Identify, then READs of the GPT; nvme_exec_command's opcode allowlist is unchanged. */
#define NVME_S1_BOOT_STATUS_OK_VALUE 0xde71ce55u
static inline bool nvme_s1_kc_boot_start(bool kc_layout, u32 boot9)
{
    return kc_layout && boot9 != NVME_S1_BOOT_STATUS_OK_VALUE;
}
#define NVME_S1_KC_BOOT_FMT "nvme-kc: boot start boot9=0x%x cpuctl=0x%x (KC layout: BOOT_STATUS precheck bypassed once, the unchanged init/Identify/GPT tail)\n"

static inline const char *nvme_s1_state_name(u32 s)
{
    return s == NVME_S1_PROBE ? "probe" : s == NVME_S1_UP ? "up" : s == NVME_S1_DEAD ? "dead" : "off";
}

static inline const char *nvme_s1_dead_name(u32 d)
{
    return d == NVME_S1_DEAD_BOOT_STATUS ? "boot-status" : d == NVME_S1_DEAD_INIT ? "init" : d == NVME_S1_DEAD_IDNS ? "idns" : "none";
}

static inline u64 nvme_s1_be64(const u8 *p)
{
    u64 v = 0;
    for (int i = 0; i < 8; i++)
        v = v << 8 | p[i];
    return v;
}

/* Once per boot, from uefi_launch before the lifeline sync: the banner, the probe and its print; in an NVME_PROBE_ONLY image
 * that is all, in an NVME_S1_HALT or NVME_MED image it goes on to the BOOT_STATUS check, nvme_init, Identify NS and the GPT.
 * False when S1 is dead (the mediator stays off). Does not park: the caller calls nvme_s1_halt() when it returns true or false
 * in a halting build. */
bool nvme_s1_bringup(void);

/* The Identify NS page nvme_s1_bringup read (4 KiB, 4 KiB aligned, kept for the mediator), or NULL before it ran or after S1 died. */
const u8 *nvme_s1_idns_page(void);
/* The number of active namespaces S1 read with Identify CNS 2 after Identify NS 1; 0 when the list was not read or was malformed (a caller then treats nn as unverified). */
u32 nvme_s1_nn(void);

struct med_window_cfg;
struct med_window;
/* med_window_check on the GPT view S1 read (both copies); -1 with reason "no-gpt" when S1 read none. */
int nvme_s1_gpt_window(const struct med_window_cfg *c, struct med_window *w, const char **reason);

struct gpt_view;
/* The GPT view S1 read (both copies), or NULL when S1 read none: the write classifier maps LBAs to entries with it. */
const struct gpt_view *nvme_s1_gpt_view(void);

struct gpt_raw;
/* The 11 raw GPT blocks S1 read (nvme_gpt.h), or NULL before S1 ran or when gpt_raw_read failed. */
const struct gpt_raw *nvme_s1_gpt_raw(void);

/* The mediator's snapshot record inside the S1 record (el2_nvme_med.c is its only writer). */
struct nvme_med_snap *nvme_s1_med_snap(void);

/* The backup entry array first LBA and the backup header LBA of the GPT S1 read, both 0 when S1 read no good backup header. */
void nvme_s1_gpt_backup(u64 *first, u64 *last);

/* NSZE and LBADS (log2 of the LBA size) of the namespace S1 identified; false before S1 is up or after it died. */
bool nvme_s1_geometry(u64 *nsze, u32 *lbads);

#ifdef NVME_S1_KC_START
/* The KC/arex one-shot ANS start behind `monitor nvme start` (nvme_s1.c), served by the parked main core: the debug core
 * posts DBG_CMD_NVME_S1_KC_START (dbg_cmd_allowed admits it only in DBG_STAGE_PARKED, where nvme_s1_halt's wfe loop serves
 * it). The one-try latch is per boot in EL2 memory and is set before the guarded probe, so a probe fault also counts.
 * Builds the per-stage answer lines into text (max bytes with the NUL); 0 when the start ran (the lines say up or dead),
 * -1 when refused (no run). */
int nvme_s1_kc_run(char *text, u32 max);
#endif

/* NVME_PROBE_ONLY and NVME_S1_HALT builds: print the halt line and park the boot core (wfe loop, never a bare wfi; the debug core
 * keeps serving the monitor). Exit path: the machine reset; the guest never launches in such a boot. Returns at once in other builds. */
void nvme_s1_halt(void);

#endif
