/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `monitor agxpwr` (AGX_PWRPROBE=1 builds, plan run 9 task A9-PWR): one fixed step, no arguments, that powers the Apple GPU's GFX
 * PMGR domain the way ApplePMGR does for the sgx clock gate and then reads the stream-A probe table, so that HWQ-A1, A4, A5, A6, Q-A2
 * and Q-A3 are answered without Windows. Pure over three callbacks (read, 32-bit write, delay): no globals it changes, no MMIO of its
 * own, no libc. The only writes are the three PS words below, and every one of them goes through agxpwr_write_allowed().
 *
 * Shim reason: none needed at run time; this is a diagnostic step of the hypervisor's monitor, not a guest-visible shim. Windows gets
 * the GPU natively (agxkmd powers the domain itself, win/gpu/agxkmd/core/agx_power.c); exit path: the step is deleted once agxkmd's own
 * probe line (agx_probe_log) has been seen on the hardware.
 *
 * The facts and their labels are the static part of the task (design.md note A9-PWR, task-A9-PWR-report.md section 1):
 *  - order AFR (360), GPX (359), GFX (362): ApplePMGR::_updateDeviceStatus <kext address> walks the parents of GFX in index order
 *    (w1 = 0x01670168: index 0 = AFR, index 1 = GPX) before GFX itself [PROVEN, recon-unk-Q5.md section 3.3];
 *  - one write per word, new = (old & 0xfffffcf0) | 0xf, then a poll of bits 7:4 == 0xf bounded by 8 ms; a word whose target and actual
 *    are already 0xf with busy bits 30/10 clear is not written; bit 28 set with target 0xf: WRITE A = old & 0xeffffcff, wait, WRITE B;
 *    bit 28 set with any other target: no write sequence exists (ApplePMGR panics) and the step stops [PROVEN, _setPSLevel
 *    <kext address>, recon-unk-Q5.md section 1; the same rule as agx_power_domain_set, agx_power.c:152-190];
 *  - the sgx gates 0x268 (616) and 0x267 (615) have no PS word; enabling them is the parent walk above, then one IODelay(10)
 * [PROVEN];
 *  - nothing is ever powered off; the domains are left on (the launcher resets the machine at the end of the run). */

#ifndef DBG_AGXPWR_H
#define DBG_AGXPWR_H

#include "types.h"

/* the GPU window (/arm-io/sgx reg[0], ioreg-devicetree.txt:12250; agx_regs.h AGX_GFX_WIN_BASE) and its length */
#define AGXPWR_GPU_WIN     0x2300000000ULL
#define AGXPWR_GPU_WIN_LEN 0x3fdc000ULL

/* PS words of the GFX parent chain: ps-groups map 51 base 0x2300e80000, 8-byte stride  */
#define AGXPWR_PS_GPX 0x2300e80000ULL
#define AGXPWR_PS_AFR 0x2300e80100ULL
#define AGXPWR_PS_CS  0x2300e80108ULL /* CS 361, AFR's only other child; read, never written */
#define AGXPWR_PS_GFX 0x2300e80110ULL

/* PS word fields */
#define AGXPWR_PS_TARGET    0x0000000fu
#define AGXPWR_PS_ACTUAL    0x000000f0u
#define AGXPWR_PS_AUTO_PM   0x10000000u
#define AGXPWR_PS_BUSY      0x40000400u
#define AGXPWR_PS_KEEP      0xfffffcf0u /* WRITE B: (old & KEEP) | 0xf */
#define AGXPWR_PS_CLEAR_APM 0xeffffcffu /* WRITE A when bit 28 is set and the target is 0xf */
#define AGXPWR_PS_ON        0xfu

/* the PS wait: 8 ms (0x2ee00 ticks of the 24 MHz timebase, recon-unk-Q5.md 2.3) as 800 polls 10 us apart, then one more read
 * (agx_regs.h AGX_PMGR_PS_WAIT_US / AGX_PMGR_PS_POLL_US); the sgx gate delay is IODelay(10) */
#define AGXPWR_WAIT_US      8000u
#define AGXPWR_POLL_US      10u
#define AGXPWR_SGX_DELAY_US 10u

struct agxpwr_domain {
    const char *name;
    u64 ps;
};
/* AFR, GPX, GFX: the power-up order */
#define AGXPWR_NDOMAINS 3u
extern const struct agxpwr_domain agxpwr_domains[AGXPWR_NDOMAINS];

struct agxpwr_word {
    const char *name;
    u64 pa;
};
/* The power words read before and after the domain step, never written: ps_gfx first (the read the step starts with), GPX, AFR,
 * CS, then the four GFX-die group words of Q-AG5-2 (AppleT6050PMGR vendor function; not on the sgx gate path
 *, so not switched here). ps_gfx and the four GFX-die words were read without a fault with GFX off (hw-run a-rd-ps-1,
 * a-rd-pm-1); GPX, AFR and CS were never read on the hardware and sit in the same PMGR island as ps_gfx (readable INFERRED). */
#define AGXPWR_NWORDS 8u
extern const struct agxpwr_word agxpwr_words[AGXPWR_NWORDS];

struct agxpwr_row {
    const char *name;
    u32 gpu_off; /* offset in the GPU window */
    u8 width;    /* 32 or 64 */
};
/* Rows 0..17 are win/gpu/agxkmd/core/agx_probe.c agx_probe_reads[] (same names, offsets, widths, order; a host test compares them);
 * rows 18..21 are the extra rows of the A8-HWQ section of hw-queue.md: fault_addr 0xd8c8 (64-bit), chip_info_04 0xd04004,
 * chip_info_0c 0xd0400c, sgx_d14000 0xd14000 (Q-A2). */
#define AGXPWR_PROBE_ROWS 18u
#define AGXPWR_NROWS      22u
extern const struct agxpwr_row agxpwr_rows[AGXPWR_NROWS];

/* One guarded access of exactly `width` bytes (4 or 8 for rd, 4 for wr32). 0: done (*val set for rd). 1: a synchronous fault, *esr
 * set. 2: an SError is pending after the access (sticky). */
struct agxpwr_io {
    void *ctx;
    int (*rd)(void *ctx, u64 pa, u32 width, u64 *val, u64 *esr);
    int (*wr32)(void *ctx, u64 pa, u32 val, u64 *esr);
    void (*udelay)(void *ctx, u32 us);
};

enum agxpwr_end {
    AGXPWR_DONE = 0,       /* every row read; domains left on */
    AGXPWR_END_BAD_IO,     /* a NULL callback: nothing read or written */
    AGXPWR_END_FAULT,      /* a fault: nothing after it was accessed */
    AGXPWR_END_SERROR,     /* an SError after an access: nothing after it was accessed */
    AGXPWR_END_UNRESOLVED, /* a PS word in a state with no PROVEN write sequence: that domain and the rest not switched */
    AGXPWR_END_TIMEOUT,    /* a domain did not come on within the wait: nothing after it written, no GPU window read */
    AGXPWR_END_GFX_OFF,    /* ps_gfx does not read on after the domain step: no GPU window read */
};

/* The smallest reply room the step runs with: a full reply is under 3 KiB (host test); with less room nothing is read or written. */
#define AGXPWR_MIN_CAP 4096u

/* True only for AGXPWR_PS_AFR, AGXPWR_PS_GPX, AGXPWR_PS_GFX. */
bool agxpwr_write_allowed(u64 pa);

/* The step: the before words, the domains in order, the sgx delay, the after words, then (only if ps_gfx bits 7:4 read 0xf after the
 * step) the rows, each `agxpwr <name> 0x<pa> = 0x<8 or 16 hex>`, stopping at the first fault (`... fault esr=0x<esr>`) or SError
 * (`... serror`). The last line is `agxpwr: done ...` or `agxpwr: stop ...`. Writes at most cap bytes with a NUL; a cut text still
 * ends in a newline. A NULL io or callback (`agxpwr: no io`) or cap < AGXPWR_MIN_CAP (`agxpwr: reply room <n> < <min>`) reads and
 * writes nothing and ends AGXPWR_END_BAD_IO. *end (may be NULL) gets the enum agxpwr_end. Returns the length. */
size_t dbg_agxpwr_run(const struct agxpwr_io *io, char *buf, size_t cap, int *end);

#endif
