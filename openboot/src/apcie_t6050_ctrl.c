/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* apcie_t6050_ctrl: the stage-2 controller rows of the T6050 cold path. See apcie_t6050_ctrl.h for
 * the row labels, the D-36 branch and the safety rules. Pure: no MMIO, no globals, no clock of its
 * own, no libc; every access goes through the bringup io seams (the host tests fake them; WU5-6's
 * hook binds the guarded MMIO, pmgr_ps_info_id, the live ADT properties and adt_get_reg). */
#include "apcie_t6050_ctrl.h"

#include "apcie_tunables.h"

/* PS word fields (same rule as stage 1: a domain is active when ACTUAL (bits 7:4) is 0xf) */
#define CTRL_PS_ACTUAL GENMASK(7, 4)
#define CTRL_PS_ON     0xfu

/* the apcie0 ADT reg indices the rows need (verdict r5 3.1: common, PHY, PHY-PHY, AXI2AF, AUS5
 * top, AUS5 AON; WU5-S2-2I adds PCIECLKGEN for the PHY sample pll word); the planner takes every
 * address as reg_pa[i] + a macOS offset */
enum {
    CTRL_REG_COMMON = 1,
    CTRL_REG_PHY = 2,
    CTRL_REG_PHYPHY = 3,
    CTRL_REG_AXI2AF = 5,
    CTRL_REG_CLKGEN = 6,
    CTRL_REG_AUS5TOP = 10,
    CTRL_REG_AUS5AON = 11,
    CTRL_N_REG = 12,
};

/* the AUS5 clock-gates indices of `_ungateAUS5PhysEnableDynPG` (PCIE 0xf34c-0xf4fc): 14, 16, 10,
 * [12, GE], 15, 17, 11, [13, GE] */
#define CTRL_N_AUS5 8u
static const u8 aus5_idx[CTRL_N_AUS5] = { 14, 16, 10, 12, 15, 17, 11, 13 };

/* the WU5-S2 bit: the PHY poll's AXI2AF observation samples it (a factual read-back of the live
 * value; WU5-S2-COLD0: nothing on this path ever writes it) — bit 31, the same bit the PHY poll
 * waits on, at the AXI2AF base of the live reg_info window */
#define CTRL_AXI2AF_BIT31 31u

/* PROVEN record names for the stage-2 PS lines, id-indexed */
static const u16 aus5_name_ids[] = { 174, 175, 176, 177, 179, 180, 181, 182 };
static const char aus5_names[][16] = { "APHY_ST0_AUS5_A", "APHY_ST1_AUS5_A", "GE0_AUS5",    "APHY_GP_AUS5_A",
                                       "APHY_ST0_AUS5",   "APHY_ST1_AUS5",   "GE1_AUS5",    "APHY_GP_AUS5" };

/* ---------------- output: the same byte helpers as the engine, no libc ---------------- */

struct out {
    char *buf;
    size_t cap, len;
};

static size_t o_strlen(const char *s)
{
    size_t n = 0;

    while (s[n])
        n++;
    return n;
}

static void o_mem(struct out *o, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (o->len + 1 >= o->cap)
            return;
        o->buf[o->len++] = s[i];
    }
}

static void o_lit(struct out *o, const char *s) { o_mem(o, s, o_strlen(s)); }

static void o_ch(struct out *o, char c)
{
    if (o->len + 1 < o->cap)
        o->buf[o->len++] = c;
}

static void o_dec(struct out *o, u32 v)
{
    char d[10];
    int n = 0;

    do {
        d[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        o_ch(o, d[--n]);
}

static void o_hex(struct out *o, u64 v)
{
    char d[16];
    int n = 0;

    if (!v) {
        o_ch(o, '0');
        return;
    }
    while (v) {
        d[n++] = "0123456789abcdef"[v & 15];
        v >>= 4;
    }
    while (n)
        o_ch(o, d[--n]);
}

static void o_hex8(struct out *o, u32 v)
{
    for (int s = 28; s >= 0; s -= 4)
        o_ch(o, "0123456789abcdef"[(v >> s) & 15]);
}

static void o_pa(struct out *o, u64 pa)
{
    o_lit(o, "0x");
    o_hex(o, pa);
}

static void o_name(struct out *o, u16 id)
{
    for (u32 i = 0; i < sizeof(aus5_name_ids) / sizeof(aus5_name_ids[0]); i++)
        if (aus5_name_ids[i] == id) {
            o_lit(o, aus5_names[i]);
            return;
        }
    o_lit(o, "ps");
    o_dec(o, id);
}

/* a cut text still ends in a newline */
static size_t o_finish(struct out *o)
{
    if (o->cap >= 2) {
        if (o->len == 0 || o->buf[o->len - 1] != '\n') {
            if (o->len + 1 >= o->cap && o->len > 0)
                o->len--;
            o->buf[o->len++] = '\n';
        }
        o->buf[o->len] = 0;
    } else if (o->cap) {
        o->buf[0] = 0;
    }
    return o->len;
}

/* ---------------- the lines ---------------- */

static void line_ps(struct out *o, u16 id, u64 pa, u32 v)
{
    o_lit(o, "pcipt-bringup: stage2 ps ");
    o_name(o, id);
    o_ch(o, ' ');
    o_pa(o, pa);
    o_lit(o, " = 0x");
    o_hex8(o, v);
    o_ch(o, '\n');
}

static void line_no_psw(struct out *o, u16 id)
{
    o_lit(o, "pcipt-bringup: stage2 ps ");
    o_name(o, id);
    o_lit(o, " (");
    o_dec(o, id);
    o_lit(o, "): no PS word, not read\n");
}

static void line_wr(struct out *o, u64 pa, u32 v, const char *label)
{
    o_lit(o, "pcipt-bringup: stage2 wr ");
    o_pa(o, pa);
    o_lit(o, " = 0x");
    o_hex8(o, v);
    o_lit(o, " (");
    o_lit(o, label);
    o_lit(o, ")\n");
}

static void line_rmw(struct out *o, u64 pa, u32 old, u32 nw, const char *label)
{
    o_lit(o, "pcipt-bringup: stage2 rmw ");
    o_pa(o, pa);
    o_lit(o, " 0x");
    o_hex8(o, old);
    o_lit(o, " -> 0x");
    o_hex8(o, nw);
    o_lit(o, " (");
    o_lit(o, label);
    o_lit(o, ")\n");
}

static void line_poll_ok(struct out *o, u64 pa, u64 us, u32 v, const char *label)
{
    o_lit(o, "pcipt-bringup: stage2 poll ");
    o_pa(o, pa);
    o_ch(o, ' ');
    o_lit(o, label);
    o_lit(o, " ok after ");
    o_dec(o, (u32)us);
    o_lit(o, " us = 0x");
    o_hex8(o, v);
    o_ch(o, '\n');
}

static void line_poll_bad(struct out *o, u64 pa, u32 v, bool want_set, const char *label)
{
    o_lit(o, "pcipt-bringup: stage2 poll ");
    o_pa(o, pa);
    o_ch(o, ' ');
    o_lit(o, label);
    o_lit(o, want_set ? " not set after " : " not clear after ");
    o_dec(o, APCIE_CTRL_POLL_MS);
    o_lit(o, " ms = 0x");
    o_hex8(o, v);
    o_ch(o, '\n');
}

/* the WU5-S2-POLL1 observation of the same poll window: whether AXI2AF +0 bit 31 reads set or
 * clear — a factual read-back of the live value, never a self-set claim (WU5-S2-COLD0: nothing on
 * this path ever writes the bit) — with the first-seen elapsed time and the final value */
static void line_poll_aux(struct out *o, u64 pa, bool set, u32 us, u32 v)
{
    o_lit(o, "pcipt-bringup: stage2 poll ");
    o_pa(o, pa);
    o_lit(o, " axi2af+0 bit31 reads ");
    o_lit(o, set ? "set after " : "clear after ");
    o_dec(o, us);
    o_lit(o, " us, final=0x");
    o_hex8(o, v);
    o_ch(o, '\n');
}

static void line_tun(struct out *o, const char *label, bool apply, int rc, const struct apcie_tun_result *r)
{
    o_lit(o, "pcipt-bringup: stage2 ");
    o_lit(o, label);
    if (rc) {
        o_lit(o, apply ? " apply refused: record " : " diff refused: record ");
        o_dec(o, (u32)r->first_bad);
        o_lit(o, " code -");
        o_dec(o, (u32)-rc);
        o_ch(o, '\n');
        return;
    }
    o_lit(o, apply ? " apply: " : " diff: ");
    o_dec(o, r->records);
    o_lit(o, " records, ");
    o_dec(o, r->written);
    o_lit(o, apply ? " written, " : " would write, ");
    o_dec(o, r->matched);
    o_lit(o, " match, ");
    o_dec(o, r->elided);
    o_lit(o, " elided\n");
}

/* the WU5-S2-AXIMARK read-only boundary marker of the same diff window: one guarded AXI2AF+0 read
 * after the diff (before STATE1) and after the PHY tunable apply (before the PHY poll); the
 * label is the location, the value is read live, never assumed */
static void line_axi0_mark(struct out *o, u32 v, const char *label)
{
    o_lit(o, "pcipt-bringup: stage2 axi0 ");
    o_lit(o, label);
    o_lit(o, " = 0x");
    o_hex8(o, v);
    o_ch(o, '\n');
}

static void line_note(struct out *o, const char *label)
{
    o_lit(o, "pcipt-bringup: stage2 ");
    o_lit(o, label);
    o_ch(o, '\n');
}

/* the WU5-S2-STATE1 read-only pre-S3 state line: AUS5 top +0x94, AON +0x5c, common +0x4, PHY +0 */
static void line_state(struct out *o, u32 top, u32 aon, u32 lane, u32 phy0)
{
    o_lit(o, "pcipt-bringup: stage2 state: top=0x");
    o_hex8(o, top);
    o_lit(o, " aon=0x");
    o_hex8(o, aon);
    o_lit(o, " lane=0x");
    o_hex8(o, lane);
    o_lit(o, " phy0=0x");
    o_hex8(o, phy0);
    o_ch(o, '\n');
}

/* WU5-S2-2I (PHY sample): the read-only six-word sample line, the sample definition words in
 * order; the label names which sample it is (pre-s3 / post-phy), every value is read live through
 * the guarded seam, never assumed */
static void line_phy_sample(struct out *o, const char *label, u32 pc, u32 pp0, u32 pp4, u32 pp8,
                        u32 lane0, u32 pll)
{
    o_lit(o, "pcipt-bringup: stage2 phy-sample ");
    o_lit(o, label);
    o_lit(o, ": pc=0x");
    o_hex8(o, pc);
    o_lit(o, " pp0=0x");
    o_hex8(o, pp0);
    o_lit(o, " pp4=0x");
    o_hex8(o, pp4);
    o_lit(o, " pp8=0x");
    o_hex8(o, pp8);
    o_lit(o, " lane0=0x");
    o_hex8(o, lane0);
    o_lit(o, " pll=0x");
    o_hex8(o, pll);
    o_ch(o, '\n');
}

/* ---------------- the planner ---------------- */
u32 apcie_t6050_aus5_ids(const struct apcie_t6050_params *p, u16 out[8])
{
    u32 n = 0;

    if (!p || !out)
        return 0;
    for (u32 i = 0; i < CTRL_N_AUS5; i++) {
        u32 gi = aus5_idx[i];

        if ((gi == 12 || gi == 13) && !p->ge_present)
            continue;
        if (gi >= p->n_gates)
            continue;
        out[n++] = (u16)(p->gates[gi] & 0xffff);
    }
    return n;
}

static int need_reg(const u64 *reg_pa, u32 n_reg, u32 i)
{
    return i < n_reg && reg_pa[i] != 0;
}

int apcie_t6050_ctrl_rows(const struct apcie_t6050_params *p, const u64 *reg_pa, u32 n_reg,
                          struct apcie_ctrl_row *rows, u32 max_rows)
{
    static const u8 need[] = { CTRL_REG_COMMON, CTRL_REG_PHY, CTRL_REG_PHYPHY,
                               CTRL_REG_AXI2AF, CTRL_REG_CLKGEN, CTRL_REG_AUS5TOP, CTRL_REG_AUS5AON };
    u16 aus5[8];
    u32 n_aus5;
    u32 n = 0;

    if (!p || !reg_pa || !rows)
        return -1;
    for (u32 i = 0; i < sizeof(need) / sizeof(need[0]); i++)
        if (!need_reg(reg_pa, n_reg, need[i]))
            return -2;
    n_aus5 = apcie_t6050_aus5_ids(p, aus5);

    /* one row at a time: the compound literals' commas stay inside the function call */
#define EMIT(r)                                                                                                        \
    do {                                                                                                               \
        if (n >= max_rows)                                                                                             \
            return -3;                                                                                                 \
        rows[n++] = (r);                                                                                               \
    } while (0)

    /* S2.0: read the AUS5 PS words (the branch input); the address fills at run time */
    for (u32 i = 0; i < n_aus5; i++)
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_PS_READ, .id = aus5[i] }));

    /* the resume group: three rows, skipped when every word reads active (D-36) */
    EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_AUS5_CHECK, .skip = 3 }));
    EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_POLL_CLEAR,
                                   .reg = CTRL_REG_AUS5TOP,
                                   .addr = reg_pa[CTRL_REG_AUS5TOP] + 0x94,
                                   .val = 1,
                                   .bound_ms = APCIE_CTRL_POLL_MS,
                                   .label = "aus5 top 0x94 bit1 (resume)" }));
    EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_RMW_SET,
                                   .reg = CTRL_REG_AUS5AON,
                                   .addr = reg_pa[CTRL_REG_AUS5AON] + 0x5c,
                                   .val = 0x4,
                                   .label = "aus5 aon 0x5c bit2 set (resume)" }));
    EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_TUN_APPLY,
                                   .reg = CTRL_REG_AXI2AF,
                                   .addr = reg_pa[CTRL_REG_AXI2AF],
                                   .len = 0x1000000,
                                   .label = "apcie-axi2af-tunables" }));

    /* S2.1, the all-active branch: reads only, the would-write count is printed */
    EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_TUN_DIFF,
                                   .reg = CTRL_REG_AXI2AF,
                                   .addr = reg_pa[CTRL_REG_AXI2AF],
                                   .len = 0x1000000,
                                   .label = "apcie-axi2af-tunables" }));

    /* WU5-S2-COLD0: the verdict (unknowns-verdict-r5.md V5-3) proves the AXI2AF applier runs only
     * on macOS's IOPlatformActiveAction path (b=1), never on the cold configure path (b=0), and
     * the 2B-2G runs answered every AXI2AF-write hypothesis (+0 alone, block A: PHY stays 0x2) —
     * so the closest cold baseline stores NOTHING to the AXI2AF window: the evidence line names
     * the skip. No MMIO of any kind. */
    EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_NOTE,
                                   .label = "axi2af writes skipped (cold path)" }));

    /* WU5-S2-AXIMARK (kept by COLD0): the read-only AXI2AF+0 sample after the diff and before
     * STATE1: the live value at the S3 boundary, still useful evidence of the untouched window.
     * No store of any kind; a faulted read stops every later MMIO with rd32's original status. */
    EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_RD_MARK,
                                   .reg = CTRL_REG_AXI2AF,
                                   .addr = reg_pa[CTRL_REG_AXI2AF] + 0,
                                   .label = "after-block" }));

    /* WU5-S2-STATE1: the read-only pre-S3 state sample, BEFORE the first S3 write; the addresses
     * resolve from the live reg windows at run time, like every other row address */
    EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_STATE1, .label = "pre-S3 state sample (read-only)" }));

    /* WU5-S2-2I (PHY sample, 1/2): the read-only six-word sample before the first S3 write, right
     * after STATE1: PHY common +0, PHY-PHY +0/+4/+8, the port-0 lane word and PCIECLKGEN
     * pll_pcie_ctl, every address resolved from the live reg windows at run time; no store of any
     * kind, and a read fault stops the run before any later MMIO with rd32's status */
    EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_PHYSAMPLE, .label = "pre-s3" }));

    /* S3 `_apcieGPInit` (PCIE 0x185d8), only for ge-lane-width 4 (0x12528-0x12530) */
    if (p->ge_lane_width == 4) {
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_TUN_APPLY,
                                       .reg = CTRL_REG_COMMON,
                                       .addr = reg_pa[CTRL_REG_COMMON],
                                       .len = 0x4000,
                                       .label = "apcie-common-tunables" })); /* absent on the M5 */
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_WR,
                                       .reg = CTRL_REG_COMMON,
                                       .addr = reg_pa[CTRL_REG_COMMON] + 0x4,
                                       .val = p->lane_cfg,
                                       .label = "common 0x4 lane-cfg" }));
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_TUN_APPLY,
                                       .reg = CTRL_REG_PHY,
                                       .addr = reg_pa[CTRL_REG_PHY],
                                       .len = 0x800000,
                                       .label = "apcie-phy-tunables" }));
        /* WU5-S2-2I (PHY sample, 2/2): the second read-only six-word sample, after the PHY tunable
         * apply and before the pre-poll marker: the same resolved addresses against the post-
         * tunables state; no store of any kind */
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_PHYSAMPLE, .label = "post-phy" }));
        /* WU5-S2-AXIMARK (2/2): the second surviving read-only AXI2AF+0 sample, after the PHY
         * tunable apply and immediately BEFORE the PHY-poll: the live value at the poll
         * boundary, against after-block. */
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_RD_MARK,
                                       .reg = CTRL_REG_AXI2AF,
                                       .addr = reg_pa[CTRL_REG_AXI2AF] + 0,
                                       .label = "pre-poll" }));
        /* PHY sample (2J): macOS `_readPhyCommonReg(0)` reads reg[2]+0x4000 (PCIE 0x175dc,
         * `add w1, w8, #0x4, lsl #12`): the refpll_clk_good poll belongs at the PHY common word,
         * not the PHY window base — the +0 word is some other state (it read 0x2 in every run) */
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_POLL_SET,
                                       .reg = CTRL_REG_PHY,
                                       .addr = reg_pa[CTRL_REG_PHY] + 0x4000,
                                       .aux_addr = reg_pa[CTRL_REG_AXI2AF],
                                       .val = 31,
                                       .bound_ms = APCIE_CTRL_POLL_MS,
                                       .label = "phy 0x4000 bit31" }));
        /* `_initializeGen5Phy` 0xec28-0xf2fc, the r6-amended rows (PROVEN) */
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_RMW_SET,
                                       .reg = CTRL_REG_PHYPHY,
                                       .addr = reg_pa[CTRL_REG_PHYPHY] + 0x4,
                                       .val = 0x10,
                                       .label = "gen5 PHY-PHY 0x4 bit4 set" }));
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_POLL_SET,
                                       .reg = CTRL_REG_PHYPHY,
                                       .addr = reg_pa[CTRL_REG_PHYPHY] + 0x8,
                                       .val = 4,
                                       .bound_ms = APCIE_CTRL_POLL_MS,
                                       .label = "gen5 PHY-PHY 0x8 bit4 phy_reset_status" }));
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_RMW_CLEAR,
                                       .reg = CTRL_REG_PHYPHY,
                                       .addr = reg_pa[CTRL_REG_PHYPHY] + 0x4,
                                       .val = 0x20,
                                       .label = "gen5 PHY-PHY 0x4 bit5 clear (macOS enable)" }));
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_POLL_SET,
                                       .reg = CTRL_REG_PHYPHY,
                                       .addr = reg_pa[CTRL_REG_PHYPHY] + 0x8,
                                       .val = 0,
                                       .bound_ms = APCIE_CTRL_POLL_MS,
                                       .label = "gen5 PHY-PHY 0x8 bit0 max_pclk_good" }));
        /* PHY sample (2J): `_writePhyCommonReg(0)` takes the same reg[2]+0x4000 (PCIE 0x1763c):
         * the mode-bit set belongs at the PHY common word */
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_RMW_SET,
                                       .reg = CTRL_REG_PHY,
                                       .addr = reg_pa[CTRL_REG_PHY] + 0x4000,
                                       .val = 0x1,
                                       .label = "phy 0x4000 bit0 set" }));
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_RMW_SET,
                                       .reg = CTRL_REG_PHYPHY,
                                       .addr = reg_pa[CTRL_REG_PHYPHY],
                                       .val = 0x08000000,
                                       .label = "phy-phy 0x0 0x08000000 set" }));
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_NOOP, .label = "gePhysEnabled (no MMIO body)" }));
    } else {
        EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_REFUSE,
                                       .label = "gp-init lanes!=4 (macOS skips _apcieGPInit and continues)" }));
    }

    /* S4 `_enableRootComplex` (PCIE 0x18cc8) with the r6-amended GTBToPTM row */
    EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_WR,
                                   .reg = CTRL_REG_COMMON,
                                   .addr = reg_pa[CTRL_REG_COMMON] + 0x54,
                                   .val = 0x140,
                                   .label = "rc common 0x54 = 0x140" }));
    EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_RMW_SET,
                                   .reg = CTRL_REG_COMMON,
                                   .addr = reg_pa[CTRL_REG_COMMON] + 0x50,
                                   .val = 0x1,
                                   .label = "gtbtoptm rc common 0x50 bit0 set" }));
    EMIT(((struct apcie_ctrl_row){ .op = APCIE_CTRL_POLL_SET,
                                   .reg = CTRL_REG_COMMON,
                                   .addr = reg_pa[CTRL_REG_COMMON] + 0x58,
                                   .val = 0,
                                   .bound_ms = APCIE_CTRL_POLL_MS,
                                   .label = "rc common 0x58 bit0" }));
#undef EMIT
    return (int)n;
}

/* ---------------- the executor ---------------- */

struct ctrl {
    const struct apcie_bringup_io *io;
    struct out o;
    struct apcie_ctrl_res res;
    int status;
    /* the PS_READ rows' resolved addresses and read values, indexed by row (set in order) */
    u64 ps_pa[APCIE_CTRL_MAX_ROWS];
    u32 ps_val[APCIE_CTRL_MAX_ROWS];
};

/* one guarded 32-bit load through the io seam; a NULL counter leaves the res totals untouched */
static bool rd32c(struct ctrl *c, u64 pa, u32 *v, u32 *ctr)
{
    u64 x = 0, esr = 0;
    int rc = c->io->rd(c->io->ctx, pa, 4, &x, &esr);

    if (rc == 0) {
        *v = (u32)x;
        if (ctr)
            (*ctr)++;
        return true;
    }
    o_lit(&c->o, "pcipt-bringup: stage2 read fault ");
    o_pa(&c->o, pa);
    o_lit(&c->o, " esr=0x");
    o_hex(&c->o, esr);
    o_ch(&c->o, '\n');
    c->status = rc == 2 ? APCIE_BRINGUP_SERROR : APCIE_BRINGUP_FAULT;
    return false;
}

static bool rd32(struct ctrl *c, u64 pa, u32 *v) { return rd32c(c, pa, v, &c->res.reads); }

/* the WU5-S2-POLL1 probe: the same guarded load as rd32, but not counted in the reads total, so the
 * exact summary line keeps its meaning (poll reads stay poll reads) */
static bool probe32(struct ctrl *c, u64 pa, u32 *v) { return rd32c(c, pa, v, NULL); }

/* one guarded 32-bit store */
static bool wr32(struct ctrl *c, u64 pa, u32 v)
{
    u64 esr = 0;
    int rc = c->io->wr32(c->io->ctx, pa, v, &esr);

    if (rc == 0) {
        c->res.writes++;
        return true;
    }
    o_lit(&c->o, "pcipt-bringup: stage2 write fault ");
    o_pa(&c->o, pa);
    o_lit(&c->o, " esr=0x");
    o_hex(&c->o, esr);
    o_ch(&c->o, '\n');
    c->status = rc == 2 ? APCIE_BRINGUP_SERROR : APCIE_BRINGUP_FAULT;
    return false;
}

/* one bounded poll: APCIE_CTRL_POLL_US steps, then one last read (the stage-1 wait shape).
 * WU5-S2-POLL1: when the row carries an aux_addr (the live-ADT AXI2AF base), every iteration also
 * samples AXI2AF +0 bit 31 after the polled read, inside the same deadline and loop — no extra
 * delay, no write or sequence change. The observation is a factual read-back (reads set/clear);
 * WU5-S2-COLD0: no AXI2AF write exists anywhere on this path, so it can never be logged as
 * self-set. A faulted probe read stops the poll before any later MMIO read or store with the
 * status rd32 recorded: no poll line, no timeout overwrite. */
static bool poll(struct ctrl *c, const struct apcie_ctrl_row *r, bool want_set)
{
    u32 v = 0, av = 0, a_final = 0, a_set_us = 0;
    bool a_set = false;

    for (u32 i = 0; i <= r->bound_ms * 1000u / APCIE_CTRL_POLL_US; i++) {
        if (!rd32(c, r->addr, &v))
            return false;
        if (((v >> r->val) & 1u) == (want_set ? 1u : 0u)) {
            if (r->aux_addr) {
                if (!probe32(c, r->aux_addr, &av))
                    return false;
                a_final = av;
                if (!a_set && ((av >> CTRL_AXI2AF_BIT31) & 1u)) {
                    a_set = true;
                    a_set_us = i * APCIE_CTRL_POLL_US;
                }
                line_poll_ok(&c->o, r->addr, (u64)i * APCIE_CTRL_POLL_US, v, r->label);
                line_poll_aux(&c->o, r->aux_addr, a_set, a_set ? a_set_us : i * APCIE_CTRL_POLL_US, a_final);
            } else {
                line_poll_ok(&c->o, r->addr, (u64)i * APCIE_CTRL_POLL_US, v, r->label);
            }
            return true;
        }
        if (r->aux_addr) {
            if (!probe32(c, r->aux_addr, &av))
                return false;
            a_final = av;
            if (!a_set && ((av >> CTRL_AXI2AF_BIT31) & 1u)) {
                a_set = true;
                a_set_us = i * APCIE_CTRL_POLL_US;
            }
        }
        if (i < r->bound_ms * 1000u / APCIE_CTRL_POLL_US)
            c->io->udelay(c->io->ctx, APCIE_CTRL_POLL_US);
    }
    line_poll_bad(&c->o, r->addr, v, want_set, r->label);
    if (r->aux_addr)
        line_poll_aux(&c->o, r->aux_addr, a_set, a_set ? a_set_us : r->bound_ms * 1000u, a_final);
    c->status = APCIE_BRINGUP_TIMEOUT;
    return false;
}

/* the tunable blob walk; base and window from the row, reads and stores through the guarded io.
 * The apcie_tun_ops hooks return no status, so a faulted read flags the context dead: every later
 * hook is inert (no MMIO access at all) and tun_row returns the failure rd32 already recorded —
 * a store can never follow a faulted read inside a walk (review round 1, Important). */
struct tun_ctx {
    struct ctrl *c;
    u64 base;
    u32 nwr;
    bool fault;
};

static u32 tun_rd(void *ctx, u32 off)
{
    struct tun_ctx *t = ctx;
    u32 v = 0;

    if (t->fault)
        return 0; /* the walk is dead: no real access after the failing one */
    if (!rd32(t->c, t->base + off, &v))
        t->fault = true;
    return v;
}

static void tun_wr(void *ctx, u32 off, u32 val)
{
    struct tun_ctx *t = ctx;

    if (t->fault)
        return; /* no store may follow a faulted read */
    if (wr32(t->c, t->base + off, val))
        t->nwr++;
}

static bool tun_row(struct ctrl *c, const struct apcie_ctrl_row *r, bool apply)
{
    const struct apcie_prop_ops *props = c->io->props;
    struct apcie_tun_ops ops;
    struct apcie_tun_result tr;
    struct tun_ctx t = { c, r->addr, 0, false };
    const void *blob;
    u32 len = 0;
    int rc;

    blob = props->getprop(props->ctx, APCIE_NODE_RC, r->label, &len);
    ops.rd32 = tun_rd;
    ops.wr32 = apply ? tun_wr : NULL; /* a NULL wr32 makes the diff read-only by construction */
    ops.mm = NULL; /* WU5-S2-AXIA: DIFFALL is answered (d-bu-s2-5); the per-record production list
                    * is suppressed so the 16 RMW lines plus the final answers fit the reply buffer;
                    * the read-only walk and its diff summary/counts stay intact */
    ops.ctx = &t;
    rc = apply ? apcie_tun_apply(blob, len, (u32)r->len, &ops, &tr) : apcie_tun_diff(blob, len, (u32)r->len, &ops, &tr);
    if (t.fault)
        return false; /* rd32 printed the fault line and set the status; the walk touched nothing after it */
    line_tun(&c->o, r->label, apply, rc, &tr);
    if (rc) {
        c->status = APCIE_BRINGUP_REFUSED; /* the pre-check refused: no access happened at all */
        return false;
    }
    if (!apply)
        c->res.would += tr.written;
    return true;
}

int apcie_t6050_ctrl_run(const struct apcie_bringup_io *io, const struct apcie_t6050_params *p,
                         char *buf, size_t cap, size_t *off, struct apcie_ctrl_res *res)
{
    struct apcie_ctrl_row rows[APCIE_CTRL_MAX_ROWS];
    u64 reg_pa[CTRL_N_REG] = { 0 };
    static const u8 need[] = { CTRL_REG_COMMON, CTRL_REG_PHY, CTRL_REG_PHYPHY,
                               CTRL_REG_AXI2AF, CTRL_REG_CLKGEN, CTRL_REG_AUS5TOP, CTRL_REG_AUS5AON };
    struct ctrl c;
    int n;

    c.io = io;
    c.o.buf = buf;
    c.o.cap = cap;
    c.o.len = off ? *off : 0;
    c.res.writes = c.res.reads = c.res.would = 0;
    c.status = APCIE_BRINGUP_OK;
    if (res)
        *res = c.res;
    if (!buf || cap == 0)
        return APCIE_BRINGUP_BAD_IO;
    if (!io || !io->rd || !io->wr32 || !io->udelay || !io->ps_info || !io->reg_info || !io->props ||
        !io->props->getprop) {
        o_lit(&c.o, "pcipt-bringup: stage2 no io\n");
        o_finish(&c.o);
        if (off)
            *off = c.o.len;
        return APCIE_BRINGUP_BAD_IO;
    }

    /* the translated register bases of the live ADT: every row address comes from here */
    for (u32 i = 0; i < sizeof(need) / sizeof(need[0]); i++) {
        u64 base = 0, len = 0;

        if (io->reg_info(io->ctx, need[i], &base, &len) || base == 0) {
            o_lit(&c.o, "pcipt-bringup: stage2 reg[");
            o_dec(&c.o, need[i]);
            o_lit(&c.o, "] unavailable\n");
            o_finish(&c.o);
            if (off)
                *off = c.o.len;
            return APCIE_BRINGUP_BAD_PARAMS;
        }
        reg_pa[need[i]] = base;
    }

    n = apcie_t6050_ctrl_rows(p, reg_pa, CTRL_N_REG, rows, APCIE_CTRL_MAX_ROWS);
    if (n < 0) {
        o_lit(&c.o, "pcipt-bringup: stage2 rows error\n");
        o_finish(&c.o);
        if (off)
            *off = c.o.len;
        return APCIE_BRINGUP_BAD_PARAMS;
    }

    /* resolve every AUS5 record before the first access, like the engine's stage-1 closure fetch */
    for (int i = 0; i < n; i++) {
        u8 fl = 0;
        u16 par[4] = { 0, 0, 0, 0 };

        if (rows[i].op != APCIE_CTRL_PS_READ)
            continue;
        if (io->ps_info(io->ctx, rows[i].id, &c.ps_pa[i], &fl, par)) {
            o_lit(&c.o, "pcipt-bringup: stage2 ps record ");
            o_dec(&c.o, rows[i].id);
            o_lit(&c.o, " unavailable\n");
            o_finish(&c.o);
            if (off)
                *off = c.o.len;
            return APCIE_BRINGUP_BAD_PARAMS;
        }
    }

    for (int i = 0; i < n && c.status == APCIE_BRINGUP_OK; i++) {
        const struct apcie_ctrl_row *r = &rows[i];
        u32 v = 0;

        switch (r->op) {
        case APCIE_CTRL_PS_READ:
            if (!c.ps_pa[i]) { /* a no_ps GE word: the branch cannot prove it active */
                line_no_psw(&c.o, r->id);
                o_lit(&c.o, "pcipt-bringup: stage2 aus5 ");
                o_name(&c.o, r->id);
                o_lit(&c.o, " (");
                o_dec(&c.o, r->id);
                o_lit(&c.o, "): no PS word: resume block refused\n");
                c.status = APCIE_BRINGUP_REFUSED;
                break;
            }
            if (!rd32(&c, c.ps_pa[i], &v))
                break;
            c.ps_val[i] = v;
            line_ps(&c.o, r->id, c.ps_pa[i], v);
            break;
        case APCIE_CTRL_AUS5_CHECK: {
            /* the values of the preceding PS_READ rows decide the branch */
            int bad = -1;

            for (int k = (int)i - 1; k >= 0 && rows[k].op == APCIE_CTRL_PS_READ; k--)
                if (FIELD_GET(CTRL_PS_ACTUAL, c.ps_val[k]) != CTRL_PS_ON) {
                    bad = k;
                    break;
                }
            if (bad >= 0) {
                /* stage 1 owns every PS write: an inactive word here means the
                 * stage-1 guarantee was bypassed; refuse by name, touch nothing. */
                o_lit(&c.o, "pcipt-bringup: stage2 aus5 ");
                o_name(&c.o, rows[bad].id);
                o_ch(&c.o, ' ');
                o_pa(&c.o, c.ps_pa[bad]);
                o_lit(&c.o, " = 0x");
                o_hex8(&c.o, c.ps_val[bad]);
                o_lit(&c.o, " not active after stage 1: resume block refused\n");
                c.status = APCIE_BRINGUP_REFUSED;
                break;
            }
            o_lit(&c.o, "pcipt-bringup: stage2 aus5 all active: resume block skipped (read-only)\n");
            i += (int)r->skip; /* jump over the resume group */
            break;
        }
        case APCIE_CTRL_POLL_SET:
            poll(&c, r, true);
            break;
        case APCIE_CTRL_POLL_CLEAR:
            poll(&c, r, false);
            break;
        case APCIE_CTRL_RMW_SET:
        case APCIE_CTRL_RMW_CLEAR:
            if (!rd32(&c, r->addr, &v))
                break;
            {
                u32 nw = r->op == APCIE_CTRL_RMW_SET ? (v | r->val) : (v & ~r->val);

                line_rmw(&c.o, r->addr, v, nw, r->label);
                wr32(&c, r->addr, nw);
            }
            break;
        case APCIE_CTRL_RD_MARK:
            /* WU5-S2-AXIMARK: one guarded read-only AXI2AF+0 sample; a faulted read breaks here,
             * before any later MMIO access, with the status rd32 recorded (never a line computed
             * from a faulted read, never a store of any kind) */
            if (!rd32(&c, r->addr, &v))
                break;
            line_axi0_mark(&c.o, v, r->label);
            break;
        case APCIE_CTRL_NOTE:
            /* WU5-S2-COLD0: the named evidence line; no MMIO of any kind */
            line_note(&c.o, r->label);
            break;
        case APCIE_CTRL_WR:
            line_wr(&c.o, r->addr, r->val, r->label);
            wr32(&c, r->addr, r->val);
            break;
        case APCIE_CTRL_TUN_DIFF:
            tun_row(&c, r, false);
            break;
        case APCIE_CTRL_STATE1: {
            /* WU5-S2-STATE1: four guarded loads, one line, no store. A faulted read breaks here,
             * before any later MMIO access, with the status rd32 recorded (the reviewed rule: never
             * compute anything from a faulted read). */
            u32 top = 0, aon = 0, lane = 0, phy0 = 0;

            if (!rd32(&c, reg_pa[CTRL_REG_AUS5TOP] + 0x94, &top))
                break;
            if (!rd32(&c, reg_pa[CTRL_REG_AUS5AON] + 0x5c, &aon))
                break;
            if (!rd32(&c, reg_pa[CTRL_REG_COMMON] + 0x4, &lane))
                break;
            if (!rd32(&c, reg_pa[CTRL_REG_PHY], &phy0))
                break;
            line_state(&c.o, top, aon, lane, phy0);
            break;
        }
        case APCIE_CTRL_PHYSAMPLE: {
            /* WU5-S2-2I (PHY sample): six guarded loads in the PHY sample definition order; a
             * faulted read breaks here, before any later MMIO access, with the status rd32
             * recorded (never a line computed from a faulted read, never a store of any kind) */
            u32 pc = 0, pp0 = 0, pp4 = 0, pp8 = 0, lane0 = 0, pll = 0;

            if (!rd32(&c, reg_pa[CTRL_REG_PHY] + 0x4000, &pc))
                break;
            if (!rd32(&c, reg_pa[CTRL_REG_PHYPHY] + 0, &pp0))
                break;
            if (!rd32(&c, reg_pa[CTRL_REG_PHYPHY] + 0x4, &pp4))
                break;
            if (!rd32(&c, reg_pa[CTRL_REG_PHYPHY] + 0x8, &pp8))
                break;
            if (!rd32(&c, reg_pa[CTRL_REG_PHY] + 0x10000, &lane0))
                break;
            if (!rd32(&c, reg_pa[CTRL_REG_CLKGEN] + 0, &pll))
                break;
            line_phy_sample(&c.o, r->label, pc, pp0, pp4, pp8, lane0, pll);
            break;
        }
        case APCIE_CTRL_TUN_APPLY:
            tun_row(&c, r, true);
            break;
        case APCIE_CTRL_NOOP:
            o_lit(&c.o, "pcipt-bringup: stage2 noop: ");
            o_lit(&c.o, r->label);
            o_ch(&c.o, '\n');
            break;
        case APCIE_CTRL_REFUSE:
            o_lit(&c.o, "pcipt-bringup: stage2 refused: ");
            o_lit(&c.o, r->label);
            o_ch(&c.o, '\n');
            break;
        }
    }

    if (c.status == APCIE_BRINGUP_OK) {
        o_lit(&c.o, "pcipt-bringup: stage2 ctrl ");
        o_dec(&c.o, c.res.writes);
        o_lit(&c.o, " writes, ");
        o_dec(&c.o, c.res.reads);
        o_lit(&c.o, " reads, ");
        o_dec(&c.o, c.res.would);
        o_lit(&c.o, " would-write, done\n");
    }
    o_finish(&c.o);
    if (off)
        *off = c.o.len;
    if (res)
        *res = c.res;
    return c.status;
}
