/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include <stdarg.h>
#include "string.h"
#include "s2probe.h"
#include "dbg/dbg_util.h"
#include "arm_cpu_regs.h"
#include "el2_guest_cfg.h"

/* The leaf attributes of el2_stage2.c: Normal inner/outer write-back, RW, AF, inner-shareable; Device-nGnRE. */
#define S2_XN     BIT(54)
#define S2_AF     BIT(10)
#define S2_SH_IS  (3UL << 8)
#define S2_AP_RW  (3UL << 6)
#define S2_NORMAL (S2_AF | S2_SH_IS | S2_AP_RW | (0xfUL << 2))
#define S2_DEVICE (S2_AF | S2_AP_RW | (0x1UL << 2) | S2_XN)

#define S2_CONT BIT(52) /* Contiguous: the 16 aligned 2 MiB entries of a 4 KiB-granule L2 form one 32 MiB translation */

#define DESC_BLOCK 0x1UL
#define DESC_TABLE 0x3UL /* a level-3 page has the same bits */

/* VTCR_EL2 as EL2_GUEST_VTCR: BIT(31) RES1, PS 42-bit, SH0/ORGN0/IRGN0 inner-shareable write-back, T0SZ 23 (41-bit IPA). */
#define VTCR_COMMON (BIT(31) | (3UL << 16) | (3UL << 12) | (1UL << 10) | (1UL << 8) | 23)
/* SL0 is a start level by the TG0 table: 4 KiB 01 = level 1, 16 KiB 10 = level 1 (00 = level 3, 01 = level 2). */
#define VTCR_4K  (VTCR_COMMON | (0UL << 14) | (1UL << 6))
#define VTCR_16K (VTCR_COMMON | (2UL << 14) | (2UL << 6))

#define IPA_LIMIT BIT(41)
#define DEV_IPA   0x200000000UL /* an MMIO Device block of the production map; only walked, never accessed */

static const char *const names[S2P_NSHAPES] = {
    "4k-l1blk",     "4k-l2blk",     "4k-l3pg",     "4k-l2blk-dev", "16k-l2blk",   "16k-l3pg",
    "4k-l2blk-32a", "4k-l2x16",     "4k-l2x15",    "4k-l2c16",     "4k-l2full",   "16k-l3full",
    "4k-prod-boot", "4k-prod-own",  "4k-prod-dev",
};

const char *s2probe_name(enum s2probe_shape sh)
{
    return (unsigned)sh < S2P_NSHAPES ? names[sh] : "?";
}

const char *s2probe_ctx_name(enum s2probe_ctx x)
{
    static const char *const n[S2P_NCTX] = {"bare", "guest"};

    return (unsigned)x < S2P_NCTX ? n[x] : "?";
}

u64 s2probe_hcr(enum s2probe_ctx x)
{
    return x == S2P_CTX_GUEST ? EL2_GUEST_HCR & ~HCR_TWI : HCR_VM | HCR_RW | HCR_E2H;
}

bool s2probe_is_prod(enum s2probe_shape sh)
{
    return sh >= S2P_4K_PROD_BOOT && sh < S2P_NSHAPES;
}

bool s2probe_is_16k(enum s2probe_shape sh)
{
    return sh == S2P_16K_L2BLK || sh == S2P_16K_L3PG || sh == S2P_16K_L3FULL;
}

u64 s2probe_ipa(enum s2probe_shape sh, u64 scratch_ipa)
{
    if (sh == S2P_4K_L2BLK_DEV || sh == S2P_4K_PROD_DEV)
        return DEV_IPA;
    if (sh == S2P_4K_L2BLK_32A)
        return scratch_ipa & ~((u64)SZ_32M - 1);
    return scratch_ipa;
}

u64 *s2probe_align(u64 *raw)
{
    return (u64 *)(((uintptr_t)raw + S2PROBE_ALIGN - 1) & ~(uintptr_t)(S2PROBE_ALIGN - 1));
}

const char *s2probe_reject(enum s2probe_shape sh, const u64 *buf, u64 ipa)
{
    if ((unsigned)sh >= S2P_NSHAPES)
        return "shape";
    if (s2probe_is_prod(sh))
        return "prod";
    if ((uintptr_t)buf & (S2PROBE_ALIGN - 1))
        return "align";
    if (ipa >= IPA_LIMIT)
        return "ipa";
    return NULL;
}

/* The 2 MiB Normal identity block of L2 entry j under ipa's gigabyte. */
static u64 l2_block(u64 ipa, u32 j)
{
    return ((ipa & ~(BIT(30) - 1)) | ((u64)j << 21)) | S2_NORMAL | DESC_BLOCK;
}

bool s2probe_build(enum s2probe_shape sh, u64 *buf, u64 ipa, struct s2probe_cfg *out)
{
    u64 *l1 = buf, *l2 = buf + SZ_16K / 8, *l3 = buf + 2 * SZ_16K / 8;
    u64 attrs = sh == S2P_4K_L2BLK_DEV ? S2_DEVICE : S2_NORMAL;
    u32 i = (ipa >> 21) & 511, grp = i & ~15U;

    if (s2probe_reject(sh, buf, ipa))
        return false;
    for (u32 k = 0; k < 3 * SZ_16K / 8; k++)
        buf[k] = 0;

    switch (sh) {
        case S2P_4K_L1BLK:
            l1[ipa >> 30] = (ipa & ~(BIT(30) - 1)) | attrs | DESC_BLOCK;
            break;
        case S2P_4K_L2BLK:
        case S2P_4K_L2BLK_DEV:
        case S2P_4K_L2BLK_32A:
            l1[ipa >> 30] = (u64)(uintptr_t)l2 | DESC_TABLE;
            l2[i] = (ipa & ~(BIT(21) - 1)) | attrs | DESC_BLOCK;
            break;
        case S2P_4K_L2X16:
        case S2P_4K_L2X15:
        case S2P_4K_L2C16:
            l1[ipa >> 30] = (u64)(uintptr_t)l2 | DESC_TABLE;
            for (u32 j = grp; j < grp + 16; j++)
                l2[j] = l2_block(ipa, j) | (sh == S2P_4K_L2C16 ? S2_CONT : 0);
            if (sh == S2P_4K_L2X15)
                l2[i ^ 1] = 0;
            break;
        case S2P_4K_L2FULL:
            l1[ipa >> 30] = (u64)(uintptr_t)l2 | DESC_TABLE;
            for (u32 j = 0; j < 512; j++)
                l2[j] = l2_block(ipa, j);
            break;
        case S2P_4K_L3PG:
            l1[ipa >> 30] = (u64)(uintptr_t)l2 | DESC_TABLE;
            l2[i] = (u64)(uintptr_t)l3 | DESC_TABLE;
            l3[(ipa >> 12) & 511] = (ipa & ~(BIT(12) - 1)) | attrs | DESC_TABLE;
            break;
        case S2P_16K_L2BLK:
            l1[(ipa >> 36) & 31] = (u64)(uintptr_t)l2 | DESC_TABLE;
            l2[(ipa >> 25) & 2047] = (ipa & ~(BIT(25) - 1)) | attrs | DESC_BLOCK;
            break;
        case S2P_16K_L3PG:
            l1[(ipa >> 36) & 31] = (u64)(uintptr_t)l2 | DESC_TABLE;
            l2[(ipa >> 25) & 2047] = (u64)(uintptr_t)l3 | DESC_TABLE;
            l3[(ipa >> 14) & 2047] = (ipa & ~(BIT(14) - 1)) | attrs | DESC_TABLE;
            break;
        case S2P_16K_L3FULL:
            l1[(ipa >> 36) & 31] = (u64)(uintptr_t)l2 | DESC_TABLE;
            l2[(ipa >> 25) & 2047] = (u64)(uintptr_t)l3 | DESC_TABLE;
            for (u32 j = 0; j < 2048; j++)
                l3[j] = ((ipa & ~(BIT(25) - 1)) | ((u64)j << 14)) | attrs | DESC_TABLE;
            break;
        default:
            return false; /* s2probe_reject names every refusal; no shape of the switch's range reaches here */
    }
    out->vtcr = s2probe_is_16k(sh) ? VTCR_16K : VTCR_4K;
    out->vttbr = (u64)(uintptr_t)buf;
    return true;
}

static void no_flush(void)
{
}

bool s2probe_build_prod(struct el2_s2 *s, struct s2probe_cfg *out)
{
    if ((uintptr_t)s & (S2PROBE_ALIGN - 1))
        return false;
    out->vttbr = el2_s2_init(s, no_flush);
    out->vtcr = EL2_GUEST_VTCR;
    return true;
}

/* A walk step: the table descriptor d points at, or NULL when the walk stops at d (invalid, or a block/page). */
static const u64 *next_table(u64 d)
{
    return (d & 3) == DESC_TABLE ? (const u64 *)(uintptr_t)(d & GENMASK(47, 12)) : NULL;
}

u64 s2probe_leaf(enum s2probe_shape sh, const struct s2probe_cfg *c, u64 ipa)
{
    const u64 *t = (const u64 *)(uintptr_t)c->vttbr;
    u64 d;

    if ((unsigned)sh >= S2P_NSHAPES || ipa >= IPA_LIMIT)
        return 0;
    if (!s2probe_is_16k(sh)) {
        d = t[ipa >> 30]; /* start level 1, four concatenated tables */
        if (!(t = next_table(d)))
            return d & 1 ? d : 0;
        d = t[(ipa >> 21) & 511];
        if (!(t = next_table(d)))
            return d & 1 ? d : 0;
        d = t[(ipa >> 12) & 511];
        return (d & 3) == DESC_TABLE ? d : 0; /* level 3: 0b11 is a page, 0b01 is reserved */
    }
    d = t[(ipa >> 36) & 31]; /* start level 1, 32 entries */
    if (!(t = next_table(d)))
        return d & 1 ? d : 0;
    d = t[(ipa >> 25) & 2047];
    if (!(t = next_table(d)))
        return d & 1 ? d : 0;
    d = t[(ipa >> 14) & 2047];
    return (d & 3) == DESC_TABLE ? d : 0;
}

u32 s2probe_put(char *buf, u32 max, u32 len, const char *fmt, ...)
{
    u32 left = len < max ? max - len : 0;
    va_list ap;
    int n;

    if (!left)
        return len;
    va_start(ap, fmt);
    n = dbg_vsnprintf(buf + len, left, fmt, ap);
    va_end(ap);
    return len + ((u32)n < left ? (u32)n : left - 1);
}

#define TRUNC_MARK "cpuscan: truncated"
#define LINE_MAX_LEN 256 /* the longest row (every field printed, 64-bit values) is about 200 bytes */

/* Appends line if it and the truncation marker still fit; false (and nothing appended) otherwise, for this and every later line. */
static bool append_line(char *out, u32 max, u32 *len, bool *trunc, const char *line)
{
    u32 n = (u32)strlen(line);

    if (*trunc || *len + n + sizeof "\n" TRUNC_MARK >= max) {
        *trunc = true;
        return false;
    }
    memcpy(out + *len, line, n + 1);
    *len += n;
    return true;
}

u32 s2probe_format_prod(int cpu, const struct s2probe_row rows[S2P_NSHAPES][S2P_NCTX], char *out, u32 max)
{
    u64 vtcr4 = 0, vtcr16 = 0, hcr[S2P_NCTX] = {0, 0};
    bool have4 = false, have16 = false, haveh[S2P_NCTX] = {false, false}, trunc = false;
    char line[LINE_MAX_LEN];
    u32 len = 0;

    if (!max)
        return 0;
    out[0] = 0;
    for (u32 i = S2P_FIRST_PROD_SET; i < S2P_NSHAPES; i++)
        for (u32 x = 0; x < S2P_NCTX; x++) {
            const struct s2probe_row *row = &rows[i][x];
            bool is16 = s2probe_is_16k((enum s2probe_shape)i);
            u64 *vtcr = is16 ? &vtcr16 : &vtcr4;
            bool *have = is16 ? &have16 : &have4;

            if (row->nobuild)
                continue;
            if (!*have && row->vtcr != S2PROBE_DEAD) {
                *vtcr = row->vtcr;
                *have = true;
            }
            if (!haveh[x] && row->hcr != S2PROBE_DEAD) {
                hcr[x] = row->hcr;
                haveh[x] = true;
            }
        }

    s2probe_put(line, sizeof line, 0, "cpuscan cpu=%d set=prod vtcr4=0x%lx vtcr16=0x%lx hcr_bare=0x%lx hcr_guest=0x%lx",
                cpu, vtcr4, vtcr16, hcr[S2P_CTX_BARE], hcr[S2P_CTX_GUEST]);
    append_line(out, max, &len, &trunc, line);
    for (u32 i = S2P_FIRST_PROD_SET; i < S2P_NSHAPES; i++)
        for (u32 x = 0; x < S2P_NCTX; x++) {
            const struct s2probe_row *row = &rows[i][x];
            const char *name = s2probe_name((enum s2probe_shape)i), *ctx = s2probe_ctx_name((enum s2probe_ctx)x);
            u32 l;

            if (row->nobuild) {
                s2probe_put(line, sizeof line, 0, "\ns2shape cpu=%d shape=%s ctx=%s nobuild=%s", cpu, name, ctx,
                            row->nobuild);
                append_line(out, max, &len, &trunc, line);
                continue;
            }
            l = s2probe_put(line, sizeof line, 0, "\ns2shape cpu=%d shape=%s ctx=%s leaf=0x%lx r=0x%lx", cpu, name, ctx,
                            row->leaf, row->r);
            if (row->w != row->r)
                l = s2probe_put(line, sizeof line, l, " w=0x%lx", row->w);
            if (row->vtcr != (s2probe_is_16k((enum s2probe_shape)i) ? vtcr16 : vtcr4))
                l = s2probe_put(line, sizeof line, l, " vtcr=0x%lx", row->vtcr);
            if (row->hcr != hcr[x])
                s2probe_put(line, sizeof line, l, " hcr=0x%lx", row->hcr);
            append_line(out, max, &len, &trunc, line);
        }
    if (trunc) /* room for it was kept by append_line, except when max is below the marker itself */
        len = s2probe_put(out, max, len, len ? "\n" TRUNC_MARK : TRUNC_MARK);
    return len;
}
