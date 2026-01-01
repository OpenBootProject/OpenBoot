/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The stage 2 shapes of "monitor cpuscan": one descriptor of one shape (granule, level, block or page,
 * Normal or Device) or a group of equal neighbours mapping ipa to itself, in a buffer the caller owns, and the
 * production map (s2probe_build_prod) in a struct el2_s2 the caller owns. Pure: no MSR, no TLB maintenance,
 * nothing here touches the live guest map. cpuscan.c walks the result with AT S12E1R/W on each core.
 */

#ifndef S2PROBE_H
#define S2PROBE_H

#include "el2_stage2.h"
#include "types.h"

/* L1 | L2 | L3 tables of 16 KiB each (4 KiB granule: four concatenated level-1 tables); the 16 KiB above are free. */
#define S2PROBE_BUF_SIZE SZ_64K
/*
 * What the tables need of the buffer's base: the 4 KiB shapes start at level 1 with four concatenated tables, whose
 * base is aligned to their 16 KiB size (VTTBR.BADDR); every other table is a multiple of 4 KiB. The image is PIE and
 * the loader only guarantees a 16 KiB base, so a link-time ALIGNED() above that does not hold at run time: the caller
 * owns S2PROBE_RAW_SIZE bytes and takes the aligned buffer out of them with s2probe_align().
 */
#define S2PROBE_ALIGN    SZ_16K
#define S2PROBE_RAW_SIZE (S2PROBE_BUF_SIZE + S2PROBE_ALIGN)
/* The part of the buffer no table uses: a page the DRAM shapes can map without hiding a table. */
#define S2PROBE_FREE_OFF (3 * SZ_16K)

/*
 * [0, S2P_FIRST_PROD_SET) are G0's six shapes (one descriptor each, "monitor cpuscan <cpu>"), the rest is the set of
 * "monitor cpuscan prod <cpu>": neighbour groups in the one table the shape already has, then the PROD shapes, which
 * walk the production map (el2_s2_init over a caller-owned struct el2_s2, s2probe_build_prod) and are not built by
 * s2probe_build.
 */
enum s2probe_shape {
    S2P_4K_L1BLK,
    S2P_4K_L2BLK,
    S2P_4K_L3PG,
    S2P_4K_L2BLK_DEV,
    S2P_16K_L2BLK,
    S2P_16K_L3PG, /* G0, unchanged */
    S2P_4K_L2BLK_32A,
    S2P_4K_L2X16,
    S2P_4K_L2X15,
    S2P_4K_L2C16,
    S2P_4K_L2FULL,
    S2P_16K_L3FULL,
    S2P_4K_PROD_BOOT,
    S2P_4K_PROD_OWN,
    S2P_4K_PROD_DEV,
    S2P_NSHAPES
};
#define S2P_FIRST_PROD_SET S2P_4K_L2BLK_32A /* "cpuscan prod" walks [S2P_FIRST_PROD_SET, S2P_NSHAPES) */

/* The HCR_EL2 a shape is walked under. */
enum s2probe_ctx { S2P_CTX_BARE, S2P_CTX_GUEST, S2P_NCTX };

struct s2probe_cfg {
    u64 vtcr, vttbr;
};

/* The first S2PROBE_ALIGN-aligned address at or above raw (raw has S2PROBE_RAW_SIZE bytes): the buf of s2probe_build. */
u64 *s2probe_align(u64 *raw);

/*
 * Why s2probe_build would refuse these arguments: "shape" (out of range), "prod" (a PROD shape: s2probe_build_prod
 * builds those), "align" or "ipa"; NULL when it would build. s2probe_build returns false exactly when this names a reason.
 */
const char *s2probe_reject(enum s2probe_shape sh, const u64 *buf, u64 ipa);

/*
 * Builds a scratch stage 2 in buf (S2PROBE_BUF_SIZE bytes, S2PROBE_ALIGN aligned) mapping ipa -> ipa with one
 * descriptor of the shape (Normal WB RW AF IS; DEV: Device-nGnRE). The tables are zeroed first, so every
 * other address is unmapped. False for what s2probe_reject names (a bad shape, a misaligned buf, an ipa outside
 * the 41-bit space, T0SZ 23); *out is untouched then.
 */
bool s2probe_build(enum s2probe_shape sh, u64 *buf, u64 ipa, struct s2probe_cfg *out);

const char *s2probe_name(enum s2probe_shape sh); /* "4k-l1blk" ... "4k-prod-dev", "?" out of range */

/* HCR_EL2 of a context: BARE VM|RW|E2H (G0's); GUEST EL2_GUEST_HCR & ~HCR_TWI, the "ichprobe smp" value. */
u64 s2probe_hcr(enum s2probe_ctx x);
const char *s2probe_ctx_name(enum s2probe_ctx x); /* "bare", "guest", "?" out of range */

/* The IPA a shape is walked at, given the scratch page: DEV shapes 0x200000000, 32A the 32 MiB-aligned one below, else it. */
u64 s2probe_ipa(enum s2probe_shape sh, u64 scratch_ipa);
bool s2probe_is_prod(enum s2probe_shape sh);
bool s2probe_is_16k(enum s2probe_shape sh); /* the shape's tables are 16 KiB granule (TG0 16 KiB) */

/*
 * The PROD shapes: el2_s2_init(s, a no-op flush) and EL2_GUEST_VTCR. s is S2PROBE_ALIGN aligned (false and nothing
 * written otherwise). The caller owns s (sizeof *s, about 4.3 MiB) and the barrier that makes it visible to another core.
 */
bool s2probe_build_prod(struct el2_s2 *s, struct s2probe_cfg *out);

/*
 * The descriptor the walk of ipa ends on, walked in software from c->vttbr for the shape's granule: a block, a page or
 * a table descriptor that the walk stops at; 0 for none (an invalid entry, an ipa outside the 41-bit space).
 */
u64 s2probe_leaf(enum s2probe_shape sh, const struct s2probe_cfg *c, u64 ipa);

/* The value of a read, a readback or an AT whose instruction faulted. */
#define S2PROBE_DEAD 0xdeadUL

/* One AT row: a shape in a context. */
struct s2probe_row {
    u64 r, w;            /* PAR_EL1 of AT S12E1R / S12E1W; 0xdead: the sequence faulted */
    u64 leaf;            /* the descriptor the walk ends on, read by the target itself (s2probe_leaf); 0 for none */
    u64 vtcr, hcr;       /* read back after the writes, before the AT; S2PROBE_DEAD when the writes or readbacks faulted */
    const char *nobuild; /* why the shape's tables were refused; NULL: they were built */
};

/* Appends the formatted text to buf[len..max) and returns the new length; a text that does not fit is cut, never overrun. */
u32 __attribute__((format(printf, 4, 5))) s2probe_put(char *buf, u32 max, u32 len, const char *fmt, ...);

/*
 * The reply of "cpuscan prod": a first line with the VTCR_EL2 readback of the first 4 KiB and the first 16 KiB row and
 * the HCR_EL2 readback of the first row of each context, then one `s2shape` line per prod shape and context (a row whose
 * readback differs from the first one's prints its own vtcr= / hcr=). A row whose readback is S2PROBE_DEAD never is the
 * reference; a readback no row made prints 0. Whole lines only: a line that does not fit (the reply keeps room for the
 * marker) ends the reply with the line `cpuscan: truncated`, so a cut reply is told from a complete one.
 * Returns the length.
 */
u32 s2probe_format_prod(int cpu, const struct s2probe_row rows[S2P_NSHAPES][S2P_NCTX], char *out, u32 max);

/* Main core; cpu may be the boot core. Formats the cpuscan and s2shape lines into out; 0, or -1 when refused. */
int cpuscan_run(int cpu, char *out, u32 max);

/* "monitor cpuscan prod <cpu>": the shapes [S2P_FIRST_PROD_SET, S2P_NSHAPES) in both contexts; same refusals as cpuscan_run. */
int cpuscan_prod_run(int cpu, char *out, u32 max);

#endif
