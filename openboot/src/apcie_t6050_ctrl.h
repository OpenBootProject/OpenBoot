/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The stage-2 controller rows of the T6050 apcie0 cold path (stream D, plan WU5-12, amended by
 * the plan): the AUS5/AXI2AF resume block as a read-and-skip sub-stage, `_apcieGPInit`
 * (including the r6-amended `_initializeGen5Phy` rows) and the RC enable, each row with its macOS
 * name, every poll bounded at 250 ms, all MMIO addresses translated from the live ADT by the caller
 * (never a literal firmware address here; the literals live in the tests' fake reg list only).
 * Pure: no MMIO, no globals, no clock of its own, no libc; every access goes through the bringup
 * io seams, so host tests fake them and WU5-6's hook binds the guarded MMIO, the live PMGR records,
 * the live ADT properties and the live ADT reg translation.
 *
 * D-36 (runs/d-bu-s1-1/console.log:296-361) read all six relevant AUS5 PS words ACTIVE after stage 1,
 * so the captured M5 path is the all-active branch: the six PS words are read again, the resume block
 * is skipped by name and the AXI2AF tunables run as a read-only diff (the would-write count is
 * printed, no store). Any inactive word is a named refusal: stage 1 owns every PS write, so stage 2 adds none, and the resume-block registers are never touched while a domain is
 * unproven. The resume rows stay in the plan, bounded and named.
 *
 * WU5-S2-STATE1: the all-active branch also prints a read-only pre-S3 state line (AUS5 top +0x94,
 * AON +0x5c, common +0x4 lane-cfg, PHY +0) before the first S3 write. It adds reads only; a read
 * fault stops the run before any later MMIO access.
 *
 * WU5-S2-2I (PHY sample, 2026-11-15): the binary-proven root cause of the never-ready PHY poll is
 * the address — macOS `_readPhyCommonReg(0)` reads reg[2]+0x4000 (0x417004000) while the stage-2
 * poll and the bit-0 RMW read reg[2]+0 — so the all-active branch gains two read-only PHY
 * samples of six u32 words each (PHY sample.md section 4), one before the first S3 write (right
 * after STATE1) and one after the apcie-phy-tunables apply: PHY common +0 (reg[2]+0x4000),
 * PHY-PHY +0/+4/+8, the port-0 lane word (reg[2]+0x10000) and PCIECLKGEN pll_pcie_ctl (reg[6]+0).
 * Every access is a guarded rd32 through the io seam and a read fault stops the run before any
 * later MMIO with rd32's status; no store of any kind is added and every existing row, the wrong
 * +0 poll included (kept so 2I isolates the diagnostic evidence), is unchanged. reg[6] joins the
 * fetched reg windows.
 *
 * PHY sample (2J, the fix on top of 2I): exactly the two affected rows move from reg[2]+0 to
 * reg[2]+0x4000 — the `phy 0x4000 bit31` poll and the `phy 0x4000 bit0 set` RMW — the address
 * macOS's `_readPhyCommonReg(0)`/`_writePhyCommonReg(0)` use (PCIE 0x175dc/0x1763c,
 * `add w1, w8, #0x4, lsl #12`). Everything else, both PHY samples included, is unchanged.
 *
 * WU5-S2-DIFFALL (answered, d-bu-s2-5): the read-only AXI2AF diff listed EVERY would-write
 * record as one compact line through the pure ops->mm callback; the d-bu-s2-5 run answered it, so
 * the production list is suppressed and the diff prints its summary/counts only. The pure callback
 * stays in apcie_tunables (its host tests pin it); the controller passes mm = NULL. The walk stays
 * read-only by construction (wr32=NULL) and a faulted read keeps rd32's original status.
 *
 * WU5-S2-AXIA/AXIMARK/AXITRACE (all superseded by WU5-S2-COLD0): the d-bu-s2-4b..2G sequence
 * answered the AXI2AF bit31 question completely — 2C proved the single +0 RMW takes yet PHY bit31
 * stays 0x2, 2F/2G proved block A (offsets 0x00-0x3c bit31) clears +0 again (the +0x34 store) —
 * while the local verdict (unknowns-verdict-r5.md V5-3) proves macOS itself never runs the AXI2AF
 * applier on the cold configure path at all: `_apcieCommonInit` (AUS5 ungate + the whole AXI2AF
 * apply) runs only for b=1 on IOPlatformActiveAction; the cold path passes b=0. Every AXI2AF write
 * here replayed a warm path on a cold block. So the all-active stage-2 path keeps the read-only
 * AXI2AF diff (its counts) and prints ONE explicit line
 * `pcipt-bringup: stage2 axi2af writes skipped (cold path)` — the +0 BIT(31) RMW, the
 * APCIE_CTRL_RMW_SET_RANGE block A, the after-rmw marker and every per-write trace are removed,
 * and no group B (0x310-0x340 bit23), group C (0x410-0x440) or all-42 apply exists. The surviving
 * two AXIMARK read-only AXI2AF+0 samples (after-block, pre-poll), the STATE1 sample, the bounded
 * PHY poll with its factual aux read-back, the resume-group skip and the probe gate are unchanged;
 * a faulted read still stops every later MMIO with rd32's original status. Exact all-active summary
 * on this base: 8 writes / 24 reads (16 AXI2AF writes, the after-rmw read and the 15 trace reads
 * removed). No power domain is ever switched off. */

/* WU5-S2-POLL1: the PHY common +0 (= PHY window +0x4000, PHY sample 2J) bit31 poll (250 ms,
 * 100 us steps) also samples AXI2AF +0 bit 31
 * at every iteration through the same live-ADT AXI2AF base — the same deadline and loop, no extra
 * delay, no write or sequence change. One line reports the read-back (set or clear, first-seen time,
 * final value): a factual observation of the live value, never a self-set claim (WU5-S2-COLD0: no
 * AXI2AF write exists anywhere on this path). A faulted probe read stops the run before any later
 * MMIO access with the fault status rd32 recorded; the probe reads are not counted in the reads
 * total (the exact summary line is unchanged).
 *
 * Never-off: the only clear-kind row is macOS's own gen5 bit-5 clear at PHY-PHY +0x4 (the plan
 * amendment, allowed by name); every other store sets bits or writes a full macOS value. No PMGR
 * word is ever written here; no DART word is ever touched. */
#ifndef APCIE_T6050_CTRL_H
#define APCIE_T6050_CTRL_H

#include "types.h"
#include "apcie_t6050_bringup.h" /* struct apcie_bringup_io, enum apcie_bringup_status */
#include "apcie_t6050_params.h"

/* Every poll is bounded at 250 ms in 100 us steps (triage Ruling; unbounded in macOS). The all-active
 * path polls four times (PHY bit 31, gen5 phy_reset_status, gen5 max_pclk_good, RC 0x58 bit 0):
 * APCIE_CTRL_BOUND_MS = 1 s, the plan's bring-up budget. */
#define APCIE_CTRL_POLL_MS 250u
#define APCIE_CTRL_POLL_US 100u
#define APCIE_CTRL_BOUND_MS (4u * APCIE_CTRL_POLL_MS)

/* PS reads (6, or 8 with GE) + the AUS5 check + the 3-row resume group + the AXI2AF diff + the
 * COLD0 evidence line + 2 AXI2AF+0 marker reads + the state sample + 2 PHY samples + 13 S3 rows
 * (or the lanes!=4 refusal) + 3 S4 rows = 31 on the M5, 33 with GE; 36 leaves headroom. */
#define APCIE_CTRL_MAX_ROWS 36u

enum apcie_ctrl_op {
    /* Read one AUS5 PS word (.id); the value feeds the AUS5_CHECK. The address is 0 here and is
     * filled from the live PMGR record at run time. */
    APCIE_CTRL_PS_READ,
    /* Decides over the preceding PS_READ rows: every word ACTUAL 0xf -> jump .skip rows (the resume
     * group) and continue with the read-only diff; any inactive -> named refusal, nothing more runs. */
    APCIE_CTRL_AUS5_CHECK,
    APCIE_CTRL_POLL_CLEAR, /* poll until (.addr & (1 << .val)) == 0, bounded at .bound_ms */
    APCIE_CTRL_POLL_SET,   /* poll until (.addr & (1 << .val)) != 0, bounded at .bound_ms; a row with
                            * .aux_addr != 0 (the PHY common 0x4000 bit31 row) also samples AXI2AF+0 bit 31 every
                            * iteration inside the same deadline and prints the observation (WU5-S2-POLL1) */
    APCIE_CTRL_RMW_SET,    /* read-modify-write: addr |= .val */
    APCIE_CTRL_RD_MARK,    /* WU5-S2-AXIMARK: one guarded read-only diagnostic sample at .addr (AXI2AF+0)
                            * printed as `stage2 axi0 <label> = 0x........`; no store of any kind, and a
                            * read fault stops the run before any later MMIO access with the fault status
                            * rd32 recorded */
    APCIE_CTRL_RMW_CLEAR,  /* read-modify-write: addr &= ~.val (the one named gen5 bit-5 clear only) */
    APCIE_CTRL_WR,         /* a full-value macOS write */
    APCIE_CTRL_TUN_DIFF,   /* apcie_tunables diff over the blob .label at .addr, window .len: reads only;
                            * the would-write count is printed (WU5-S2-DIFFALL is answered: the per-record
                            * production list is suppressed, the walk's own counts stay intact) */
    APCIE_CTRL_STATE1,     /* WU5-S2-STATE1: the read-only pre-S3 state sample; reads AUS5 top +0x94, AUS5 AON
                            * +0x5c, common +0x4 and PHY +0 (resolved from the live reg windows at run time)
                            * and prints one line; no store, and a read fault stops the run before any
                            * later MMIO access with the fault status rd32 recorded */
    APCIE_CTRL_PHYSAMPLE,     /* WU5-S2-2I (PHY sample): the read-only six-word diagnostic sample; every address
                            * resolves from the live reg windows at run time (reg[2]+0x4000, reg[3]+0/+4/+8,
                            * reg[2]+0x10000, reg[6]+0), the sample prints one `stage2 phy-sample <label>:` line;
                            * no store of any kind exists, and a read fault stops the run before any later
                            * MMIO access with the fault status rd32 recorded */
    APCIE_CTRL_TUN_APPLY,  /* the same as an apply (the resume group; not run when all AUS5 words are on) */
    APCIE_CTRL_NOTE,       /* WU5-S2-COLD0: a named evidence line with no MMIO of any kind; the executor
                            * prints `pcipt-bringup: stage2 <label>` (the AXI2AF cold-path skip) */
    APCIE_CTRL_NOOP,       /* a named macOS step with no MMIO body (gePhysEnabled) */
    APCIE_CTRL_REFUSE,     /* a row whose effect is not known: refuse by name */
};

struct apcie_ctrl_row {
    enum apcie_ctrl_op op;
    u16 id;  /* PS_READ: the PMGR device id */
    u16 reg; /* the apcie0 ADT reg index the address was translated from (diagnostics/scan; 0 for PS rows) */
    u64 addr; /* PS_READ: 0 (filled at run time); every other MMIO row: the full CPU pa */
    u64 len;  /* TUN rows: the window size the blob offsets are checked against */
    u64 aux_addr; /* POLL rows: the AXI2AF probe base (the live reg_info AXI2AF base): every poll
                   * iteration also samples aux_addr + 0 bit 31 within the same deadline, no extra
                   * delay, and prints the factual read-back (set/clear); 0 = no probe.
                   * Every other row: 0. */
    u32 val;  /* WR: the value; RMW_SET/CLEAR: the mask; POLL: the bit number */
    u32 skip; /* AUS5_CHECK: the number of resume-group rows to jump over */
    u32 bound_ms; /* POLL rows: the bound (APCIE_CTRL_POLL_MS); 0 elsewhere */
    const char *label; /* the macOS name of the row (also the ADT property name of the TUN rows) */
};

struct apcie_ctrl_res {
    u32 writes; /* MMIO stores of the controller rows (the summary line prints the same) */
    u32 reads;  /* MMIO loads: PS words, RMW reads, marker/trace reads, poll reads, tunable walks */
    u32 would;  /* the AXI2AF diff would-write count */
};

/* The AUS5 gate indices of the plan (14, 16, 10, [12, GE], 15, 17, 11, [13, GE]) as PMGR device ids,
 * in the macOS `_ungateAUS5PhysEnableDynPG` order. Returns the count (6, or 8 when p->ge_present). */
u32 apcie_t6050_aus5_ids(const struct apcie_t6050_params *p, u16 out[8]);

/* Build the stage-2 row list. reg_pa[i] is the translated CPU base of apcie0 ADT reg entry i (0 or
 * i >= n_reg = absent). Needed: 1 (common, 0x4000 window), 2 (PHY, 0x800000), 3 (PHY-PHY), 5
 * (AXI2AF, 0x1000000), 6 (PCIECLKGEN, pll_pcie_ctl at +0, the PHY sample's PLL word), 10 (AUS5
 * top) and 11 (AUS5 AON); the addresses in the returned rows are
 * reg_pa[i] + the macOS offset, never a literal. ge_lane_width != 4 emits the named
 * `gp-init lanes!=4` refusal instead of the S3 rows (PCIE 0x12528-0x12530). Returns the row count,
 * or a negative code: -1 a NULL argument, -2 a needed reg index absent, -3 rows capacity. */
int apcie_t6050_ctrl_rows(const struct apcie_t6050_params *p, const u64 *reg_pa, u32 n_reg,
                          struct apcie_ctrl_row *rows, u32 max_rows);

/* Run the controller rows through the io seams, appending the diagnostic lines to buf at *off (cap
 * bytes total; a cut text still ends in a newline). Every store and load is guarded; a fault, SError,
 * timeout, refusal or bad blob stops the run with the matching enum apcie_bringup_status and nothing
 * after the failing access is touched. res (may be NULL) gets writes/reads/would. Returns the status
 * (APCIE_BRINGUP_OK when every row ran). */
int apcie_t6050_ctrl_run(const struct apcie_bringup_io *io, const struct apcie_t6050_params *p,
                         char *buf, size_t cap, size_t *off, struct apcie_ctrl_res *res);

#endif
