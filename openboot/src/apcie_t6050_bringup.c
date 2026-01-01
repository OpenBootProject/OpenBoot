/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The bounded apcie bring-up engine, stages 0, 1 and 3 (stream D, plan WU5-2/WU5-3); stage 2 delegates to
 * apcie_t6050_ctrl (plan WU5-12); labels and rules in apcie_t6050_bringup.h. Pure: no MMIO, no
 * globals, no clock of its own, no libc (a few byte helpers). */
#include "apcie_t6050_bringup.h"

#include "apcie_t6050_ctrl.h"

/* PS word fields (apcie_t6050_ps.c) */
#define BR_PS_ACTUAL GENMASK(7, 4)
#define BR_PS_TARGET GENMASK(3, 0)
#define BR_PS_ON     0xfu
#define BR_POLL_US   10u /* the per-word wait polls at this interval, then one last read (the plan R-c) */

#define BR_N_PREREQ 6u
#define BR_N_WRITE  7u
#define BR_MAX_RECS 64u  /* the gate ids plus their parent closure (21 on the M5) */
#define BR_MAX_ROWS 32u  /* the M5 plan is 16 rows (9 CHECK_ON + 7 PS_ON) */
#define BR_MAX_DEPTH 32u /* the real tree is <= 5 deep; beyond this the parent graph is cyclic */

/* The six prerequisites of the plan item 1, in WU5-16 emission order (FAB7_SOC last: it guards PHY_SW).
 * Read only: a word that is not ACTUAL = TARGET = 0xf stops the stage before any store. */
static const u16 br_prereq[BR_N_PREREQ] = { 141, 137, 142, 139, 140, 149 };

/* The only ids stage 1 may write: SYS_GP, SYS_ST0, SYS_ST1, PHY_SW, ST0_AUS5, ST1_AUS5,
 * GP_AUS5. Every store carries TARGET 0xf; nothing is ever switched off. */
static const u16 br_write_ids[BR_N_WRITE] = { 143, 144, 145, 156, 179, 180, 182 };

/* PROVEN record names for the log lines, id-indexed; an id outside the table prints as ps<id>.
 * Parallel arrays, not a pointer table: the pure check reads a d-symbol as a global. */
static const u16 br_name_ids[] = { 49,   137,  138,  139,  140,  141,  142,  143,  144,  145,  149,  151,
                                   156,  174,  175,  176,  177,  179,  180,  181,  182 };
static const char br_names[][16] = { "FAB0_PIOGW",   "APCIE_GP",      "APCIE_GE",      "APCIE_ST0",
                                     "APCIE_ST1",    "FAB6_SOC",      "ANS",           "APCIE_SYS_GP",
                                     "APCIE_SYS_ST0", "APCIE_SYS_ST1", "FAB7_SOC",     "APCIE_SYS_GE",
                                     "APCIE_PHY_SW", "APHY_ST0_AUS5_A", "APHY_ST1_AUS5_A", "GE0_AUS5",
                                     "APHY_GP_AUS5_A", "APHY_ST0_AUS5", "APHY_ST1_AUS5", "GE1_AUS5",
                                     "APHY_GP_AUS5" };

/* ---------------- output: a few byte helpers, no libc ---------------- */

struct out {
    char *buf;
    size_t cap, len;
};

static size_t br_slen(const char *s)
{
    size_t n = 0;

    while (s[n])
        n++;
    return n;
}

/* store at most cap - 1 bytes (the NUL room); the length is what was stored */
static void out_mem(struct out *o, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (o->len + 1 >= o->cap)
            return;
        o->buf[o->len++] = s[i];
    }
}

static void out_lit(struct out *o, const char *s) { out_mem(o, s, br_slen(s)); }

static void out_ch(struct out *o, char c)
{
    if (o->len + 1 < o->cap)
        o->buf[o->len++] = c;
}

static void out_dec(struct out *o, u32 v)
{
    char d[10];
    int n = 0;

    do {
        d[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        out_ch(o, d[--n]);
}

static void out_signed(struct out *o, int v)
{
    if (v < 0) {
        out_ch(o, '-');
        out_dec(o, (u32)-v);
    } else {
        out_dec(o, (u32)v);
    }
}

/* minimal lowercase hex (no leading zeros) */
static void out_hex(struct out *o, u64 v)
{
    char d[16];
    int n = 0;

    if (!v) {
        out_ch(o, '0');
        return;
    }
    while (v) {
        d[n++] = "0123456789abcdef"[v & 15];
        v >>= 4;
    }
    while (n)
        out_ch(o, d[--n]);
}

static void out_hex8(struct out *o, u32 v)
{
    for (int s = 28; s >= 0; s -= 4)
        out_ch(o, "0123456789abcdef"[(v >> s) & 15]);
}

static void out_hex2(struct out *o, u32 v)
{
    out_ch(o, "0123456789abcdef"[(v >> 4) & 15]);
    out_ch(o, "0123456789abcdef"[v & 15]);
}

static void out_pa(struct out *o, u64 pa)
{
    out_lit(o, "0x");
    out_hex(o, pa);
}

static void out_name(struct out *o, u16 id)
{
    for (u32 i = 0; i < sizeof(br_name_ids) / sizeof(br_name_ids[0]); i++)
        if (br_name_ids[i] == id) {
            out_lit(o, br_names[i]);
            return;
        }
    out_lit(o, "ps");
    out_dec(o, id);
}

/* a cut text still ends in a newline */
static size_t out_finish(struct out *o)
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

/* ---------------- the log lines ---------------- */

static void line_word(struct out *o, u16 id, u64 pa, u32 v, const char *tail)
{
    out_lit(o, "pcipt-bringup: ps ");
    out_name(o, id);
    out_ch(o, ' ');
    out_pa(o, pa);
    out_lit(o, " = 0x");
    out_hex8(o, v);
    out_lit(o, tail);
    out_ch(o, '\n');
}

static void line_write(struct out *o, u16 id, u64 pa, u32 old, u32 nw, const char *what)
{
    out_lit(o, "pcipt-bringup: ps ");
    out_name(o, id);
    out_ch(o, ' ');
    out_pa(o, pa);
    out_lit(o, " write 0x");
    out_hex8(o, old);
    out_lit(o, " -> 0x");
    out_hex8(o, nw);
    out_lit(o, " (");
    out_lit(o, what);
    out_lit(o, ")\n");
}

static void line_on_after(struct out *o, u16 id, u32 us, u32 v)
{
    out_lit(o, "pcipt-bringup: ps ");
    out_name(o, id);
    out_lit(o, " on after ");
    out_dec(o, us);
    out_lit(o, " us = 0x");
    out_hex8(o, v);
    out_ch(o, '\n');
}

static void line_not_on(struct out *o, u16 id, u64 pa, u32 v)
{
    out_lit(o, "pcipt-bringup: ps ");
    out_name(o, id);
    out_ch(o, ' ');
    out_pa(o, pa);
    out_lit(o, " not on after ");
    out_dec(o, APCIE_PS_WAIT_US);
    out_lit(o, " us = 0x");
    out_hex8(o, v);
    out_ch(o, '\n');
}

static void line_stop28(struct out *o, u16 id, u64 pa, u32 w)
{
    out_lit(o, "pcipt-bringup: ps ");
    out_name(o, id);
    out_ch(o, ' ');
    out_pa(o, pa);
    out_lit(o, " = 0x");
    out_hex8(o, w);
    out_lit(o, ": bit 28 set with target 0x");
    out_hex(o, w & BR_PS_TARGET);
    out_lit(o, ": no PROVEN sequence\n");
}

static void line_rd_fault(struct out *o, u16 id, u64 pa, u64 esr)
{
    out_lit(o, "pcipt-bringup: ps ");
    out_name(o, id);
    out_ch(o, ' ');
    out_pa(o, pa);
    out_lit(o, " fault esr=0x");
    out_hex(o, esr);
    out_ch(o, '\n');
}

static void line_rd_serror(struct out *o, u16 id, u64 pa)
{
    out_lit(o, "pcipt-bringup: ps ");
    out_name(o, id);
    out_ch(o, ' ');
    out_pa(o, pa);
    out_lit(o, " serror\n");
}

static void line_wr_fault(struct out *o, u16 id, u64 pa, u64 esr)
{
    out_lit(o, "pcipt-bringup: ps ");
    out_name(o, id);
    out_ch(o, ' ');
    out_pa(o, pa);
    out_lit(o, " write fault esr=0x");
    out_hex(o, esr);
    out_ch(o, '\n');
}

static void line_wr_serror(struct out *o, u16 id, u64 pa)
{
    out_lit(o, "pcipt-bringup: ps ");
    out_name(o, id);
    out_ch(o, ' ');
    out_pa(o, pa);
    out_lit(o, " write serror\n");
}

static void line_no_psw(struct out *o, u16 id)
{
    out_lit(o, "pcipt-bringup: ps ");
    out_name(o, id);
    out_lit(o, " (");
    out_dec(o, id);
    out_lit(o, "): no PS word, not read\n");
}

/* stage-3 read-back/result lines (plan WU5-3; the write-case form is the HWQ-D-37 amendment):
 * left = the written on-value, right = the READ_KEY readback, rc = the SMC result */
static void line_s3_smc(struct out *o, bool wrote, u32 on, u32 val, bool mismatch)
{
    out_lit(o, "pcipt-bringup: stage3 smc gP13 ");
    if (wrote) {
        out_ch(o, '0');
        out_ch(o, 'x');
        out_hex8(o, on);
        out_lit(o, " -> 0x");
    } else {
        out_lit(o, "-> 0x");
    }
    out_hex8(o, val);
    out_lit(o, " rc=0");
    out_lit(o, mismatch ? " mismatch\n" : "\n");
}

static void line_s3_none(struct out *o, u32 rc)
{
    out_lit(o, "pcipt-bringup: stage3 smc gP13 -> none rc=");
    out_dec(o, rc);
    out_ch(o, '\n');
}

static void out_refusal(struct out *o, u32 stage)
{
    switch (stage) {
    case 4:
#ifndef PCIE_WLAN_PWR_LINK
        out_lit(o, "pcipt-bringup: stage4 refused: wu5-9/wu5-8 (port sequence and pin-80 rows not implemented)");
#endif /* under PCIE_WLAN_PWR_LINK stage 4 runs: no refusal line */
        break;
    case 5:
        out_lit(o, "pcipt-bringup: stage5 refused: wu5-9 (LTSSM and link-wait rows not implemented)");
        break;
    case 6:
        out_lit(o, "pcipt-bringup: stage6 refused: wu5-4 (RID2SID writer not implemented)");
        break;
    default:
        break;
    }
}

size_t apcie_bringup_refusal_line(u32 stage, char *buf, size_t cap)
{
    struct out o = { buf, cap, 0 };

    if (!buf || cap == 0)
        return 0;
    out_refusal(&o, stage);
    o.buf[o.len] = 0;
    return o.len;
}

bool apcie_bringup_write_id_allowed(u16 id)
{
    for (u32 i = 0; i < BR_N_WRITE; i++)
        if (br_write_ids[i] == id)
            return true;
    return false;
}

bool apcie_bringup_launch_ok(const struct apcie_bringup_res *res)
{
    if (!res || res->status != APCIE_BRINGUP_OK)
        return false;
#ifdef PCIE_WLAN_PWR_LINK
    return res->pwr != 0; /* the stage-3 write-ack + delay witness; gp13 is history here */
#else
    return res->gp13 == APCIE_PWR_ON;
#endif
}

/* The engine-health predicate is status-only. The post-bring-up DART probe has the stronger
 * power predicate below: engine-clean is not enough when the module is unpowered. */
bool apcie_bringup_engine_ok(const struct apcie_bringup_res *res)
{
    return res && res->status == APCIE_BRINGUP_OK;
}

/* 2J hardware: engine-clean + gP13 UNKNOWN allowed the DART probe to start and the machine went
 * dark before any guest output. Probe only with a clean engine AND a confirmed-ON module; UNKNOWN
 * and OFF fail closed, as do refusal/fault/timeout/SError and a hook that never ran. */
bool apcie_bringup_probe_ok(const struct apcie_bringup_res *res)
{
    if (!apcie_bringup_engine_ok(res))
        return false;
#ifdef PCIE_WLAN_PWR_LINK
    return res->pwr != 0 && res->link != 0; /* the DART probe additionally requires the trained link */
#else
    return res->gp13 == APCIE_PWR_ON;
#endif
}

/* ---------------- the engine ---------------- */

struct bringup {
    const struct apcie_bringup_io *io;
    struct out o;
    struct apcie_t6050_params p;
    struct apcie_ps_rec recs[BR_MAX_RECS];
    u32 nrecs;
    struct apcie_ps_row rows[BR_MAX_ROWS];
    int nrows;
    bool checked[BR_MAX_ROWS];
    u16 writes;
    int status;
    u8 stage;
    u8 gp13;
    /* the adopted SMC session, preserved from stage 0 for stage 3 (never re-claimed) */
    u64 smc_win;
    u8 smc_next_id;
    u8 s0_class; /* enum apcie_pwr_state of the stage-0 read */
    u32 s0_key_size;
    bool s0_done;
    /* the power-link experiment (PCIE_WLAN_PWR_LINK) */
    bool pwr; /* stage-3 WRITE_KEY ack + the one 100 ms delay ran */
    bool link; /* stage-4 LINKSTS bit0 seen */
    u64 port_base;  /* the stage-3 precheck's port window (reg_info(16)) */
    u64 gpio_base;  /* the gpio0 window of the fn_perst pin */
    u32 perst_pin;  /* the live fn_perst pin number */
};

static const struct apcie_ps_rec *find_rec(const struct bringup *b, u16 id)
{
    for (u32 i = 0; i < b->nrecs; i++)
        if (b->recs[i].id == id)
            return &b->recs[i];
    return NULL;
}

/* Fetch the record of id and, recursively, of every parent slot (the v2 walk reaches FAB7_SOC through the
 * no_ps SYS_GE record, unk-R6-Q1-r6), so the planner sees the same closure the walk will meet. */
static int fetch_rec(struct bringup *b, u16 id, u32 depth)
{
    if (!id || find_rec(b, id))
        return 0;
    if (depth > BR_MAX_DEPTH || b->nrecs >= BR_MAX_RECS) {
        out_lit(&b->o, "pcipt-bringup: ps record walk bound exceeded\n");
        return -1;
    }
    u64 pa = 0;
    u8 fl = 0;
    u16 par[4] = { 0, 0, 0, 0 };

    if (b->io->ps_info(b->io->ctx, id, &pa, &fl, par)) {
        out_lit(&b->o, "pcipt-bringup: ps record ");
        out_dec(&b->o, id);
        out_lit(&b->o, " unavailable\n");
        return -1;
    }
    struct apcie_ps_rec *r = &b->recs[b->nrecs++];

    r->id = id;
    r->flags = fl;
    r->_pad = 0;
    r->ps_addr = pa;
    for (u32 i = 0; i < 4; i++)
        r->parents[i] = par[i];
    for (u32 i = 0; i < 4; i++)
        if (fetch_rec(b, par[i], depth + 1))
            return -1;
    return 0;
}

static int find_check_row(const struct bringup *b, u16 id)
{
    for (int i = 0; i < b->nrows; i++)
        if (b->rows[i].op == APCIE_PS_CHECK_ON && b->rows[i].id == id)
            return i;
    return -1;
}

/* one guarded 32-bit load through the io seam */
static bool rd32(struct bringup *b, u16 id, u64 pa, u32 *v)
{
    u64 x = 0, esr = 0;
    int rc = b->io->rd(b->io->ctx, pa, 4, &x, &esr);

    if (rc == 0) {
        *v = (u32)x;
        return true;
    }
    if (rc == 2) {
        line_rd_serror(&b->o, id, pa);
        b->status = APCIE_BRINGUP_SERROR;
    } else {
        line_rd_fault(&b->o, id, pa, esr);
        b->status = APCIE_BRINGUP_FAULT;
    }
    return false;
}

/* a stage-3 pre-check read: not a PS word, so the line names the plain address; read-only */
static bool rd32s3(struct bringup *b, u64 pa, u32 *v)
{
    u64 x = 0, esr = 0;
    int rc = b->io->rd(b->io->ctx, pa, 4, &x, &esr);

    if (rc == 0) {
        *v = (u32)x;
        return true;
    }
    out_lit(&b->o, "pcipt-bringup: stage3 read 0x");
    out_hex(&b->o, pa);
    if (rc == 2) {
        out_lit(&b->o, " serror\n");
        b->status = APCIE_BRINGUP_SERROR;
    } else {
        out_lit(&b->o, " fault esr=0x");
        out_hex(&b->o, esr);
        out_ch(&b->o, '\n');
        b->status = APCIE_BRINGUP_FAULT;
    }
    return false;
}

/* one guarded 32-bit store; only the caller's allow-list check precedes it */
static bool wr32(struct bringup *b, u16 id, u64 pa, u32 old, u32 nw, const char *what)
{
    u64 esr = 0;
    int rc;

    line_write(&b->o, id, pa, old, nw, what);
    rc = b->io->wr32(b->io->ctx, pa, nw, &esr);
    if (rc == 2) {
        line_wr_serror(&b->o, id, pa);
        b->status = APCIE_BRINGUP_SERROR;
        return false;
    }
    if (rc) {
        line_wr_fault(&b->o, id, pa, esr);
        b->status = APCIE_BRINGUP_FAULT;
        return false;
    }
    b->writes++;
    return true;
}

/* ApplePMGR's wait (APCIE_PS_WAIT_US, the plan R-c): polls BR_POLL_US apart, then one last load */
static bool wait_on(struct bringup *b, u16 id, u64 pa)
{
    u32 v = 0;

    for (u32 i = 0; i <= APCIE_PS_WAIT_US / BR_POLL_US; i++) {
        if (!rd32(b, id, pa, &v))
            return false;
        if (FIELD_GET(BR_PS_ACTUAL, v) == BR_PS_ON) {
            line_on_after(&b->o, id, i * BR_POLL_US, v);
            return true;
        }
        if (i < APCIE_PS_WAIT_US / BR_POLL_US)
            b->io->udelay(b->io->ctx, BR_POLL_US);
    }
    line_not_on(&b->o, id, pa, v);
    b->status = APCIE_BRINGUP_TIMEOUT;
    return false;
}

/* a CHECK_ON row: read, must be ACTUAL = TARGET = 0xf, never written (rule R-a of the plan) */
static bool check_row(struct bringup *b, int rowidx, bool prereq)
{
    const struct apcie_ps_row *r = &b->rows[rowidx];
    u32 v;

    if (!rd32(b, r->id, r->ps_addr, &v))
        return false;
    if (FIELD_GET(BR_PS_ACTUAL, v) != BR_PS_ON || FIELD_GET(BR_PS_TARGET, v) != BR_PS_ON) {
        if (r->id == 149) /* FAB7_SOC guards PHY_SW; the R6-Q1 line, verbatim of the plan */
            out_lit(&b->o, "pcipt-bringup: stop before PHY_SW: FAB7_SOC off, UNRESOLVED\n");
        else {
            out_lit(&b->o, "pcipt-bringup: parent ");
            out_name(&b->o, r->id);
            out_ch(&b->o, ' ');
            out_pa(&b->o, r->ps_addr);
            out_lit(&b->o, " = 0x");
            out_hex8(&b->o, v);
            out_lit(&b->o, prereq ? " not on: nothing written\n" : " not on: stop, nothing more written\n");
        }
        b->status = APCIE_BRINGUP_PARENT_OFF;
        return false;
    }
    b->checked[rowidx] = true;
    line_word(&b->o, r->id, r->ps_addr, v, " on, not written");
    return true;
}

/* one PS_ON row: the allow-list first, then ApplePMGR's per-word rule on the read-back old value */
static bool ps_on_row(struct bringup *b, const struct apcie_ps_row *r)
{
    u32 old, a = 0, wb = 0;
    enum ps_act act;

    if (!apcie_bringup_write_id_allowed(r->id)) {
        out_lit(&b->o, "pcipt-bringup: ");
        out_name(&b->o, r->id);
        out_ch(&b->o, ' ');
        out_pa(&b->o, r->ps_addr);
        out_lit(&b->o, ": write refused, not a stage-1 write id\n");
        b->status = APCIE_BRINGUP_REFUSED;
        return false;
    }
    if (!rd32(b, r->id, r->ps_addr, &old))
        return false;
    act = apcie_ps_next(old, &a, &wb);
    if (act == PS_SKIP) {
        line_word(&b->o, r->id, r->ps_addr, old, " on, not written");
        return true;
    }
    if (act == PS_STOP) {
        line_stop28(&b->o, r->id, r->ps_addr, old);
        b->status = APCIE_BRINGUP_UNRESOLVED;
        return false;
    }
    if (act == PS_WRITE_A_B)
        return wr32(b, r->id, r->ps_addr, old, a, "bit 28 cleared, WRITE A") && wait_on(b, r->id, r->ps_addr) &&
               wr32(b, r->id, r->ps_addr, a, wb, "WRITE B") && wait_on(b, r->id, r->ps_addr);
    return wr32(b, r->id, r->ps_addr, old, wb, "WRITE B") && wait_on(b, r->id, r->ps_addr);
}

/* true when the write row has a parent whose CHECK_ON row has not run yet */
static bool guards_pending(const struct bringup *b, const struct apcie_ps_row *r)
{
    const struct apcie_ps_rec *rec = find_rec(b, r->id);

    if (!rec)
        return false;
    for (u32 i = 0; i < 4; i++) {
        int ci = find_check_row(b, rec->parents[i]);

        if (ci >= 0 && !b->checked[ci])
            return true;
    }
    return false;
}

/* Run every CHECK_ON row that has not run yet, ordered by the write rows they guard (the three `_A` guards
 * come out in the macOS AUS5 order ST0, ST1, GP, the plan item 2, not in the walk's CHECK order). */
static bool run_guard_rows(struct bringup *b)
{
    for (int i = 0; i < b->nrows; i++) {
        const struct apcie_ps_rec *rec;

        if (b->rows[i].op != APCIE_PS_ON)
            continue;
        rec = find_rec(b, b->rows[i].id);
        if (!rec)
            continue;
        for (u32 k = 0; k < 4; k++) {
            int ci = find_check_row(b, rec->parents[k]);

            if (ci >= 0 && !b->checked[ci] && !check_row(b, ci, false))
                return false;
        }
    }
    return true;
}

/* stage 1: the reviewed rows of the plan over the live records (labels in apcie_t6050_bringup.h) */
static int stage1(struct bringup *b)
{
    /* the record closure, then the WU5-15 plan */
    for (u32 i = 0; i < b->p.n_gates; i++)
        if (fetch_rec(b, (u16)(b->p.gates[i] & 0xffff), 0))
            return APCIE_BRINGUP_BAD_PARAMS;
    b->nrows = apcie_t6050_ps_rows(&b->p, b->recs, b->nrecs, b->rows, BR_MAX_ROWS);
    if (b->nrows < 0) {
        out_lit(&b->o, "pcipt-bringup: ps rows error ");
        out_signed(&b->o, b->nrows);
        out_ch(&b->o, '\n');
        return APCIE_BRINGUP_BAD_PARAMS;
    }

    /* the six prerequisites in WU5-16 order; a parent off stops the stage before any store */
    for (u32 i = 0; i < BR_N_PREREQ; i++) {
        int ci = find_check_row(b, br_prereq[i]);

        if (ci < 0) {
            out_lit(&b->o, "pcipt-bringup: ps plan missing prereq ");
            out_dec(&b->o, br_prereq[i]);
            out_ch(&b->o, '\n');
            return APCIE_BRINGUP_BAD_PARAMS;
        }
        if (!check_row(b, ci, true))
            return b->status;
    }

    /* the seven PS words in the planner's order; the `_A` guards run before the first write they protect */
    for (int i = 0; i < b->nrows; i++) {
        if (b->rows[i].op != APCIE_PS_ON)
            continue;
        if (guards_pending(b, &b->rows[i]) && !run_guard_rows(b))
            return b->status;
        if (!ps_on_row(b, &b->rows[i]))
            return b->status;
    }

    /* the ps read-back: every gate word with a PS word in ADT gate order, then FAB6_SOC and FAB7_SOC */
    u32 reads = 0;

    for (u32 i = 0; i < b->p.n_gates; i++) {
        u16 id = (u16)(b->p.gates[i] & 0xffff);
        const struct apcie_ps_rec *rec = find_rec(b, id);
        u32 v;

        if (!rec)
            continue; /* cannot happen: the closure fetched every gate id */
        if (!rec->ps_addr) {
            line_no_psw(&b->o, id);
            continue;
        }
        if (!rd32(b, id, rec->ps_addr, &v))
            return b->status;
        line_word(&b->o, id, rec->ps_addr, v, "");
        reads++;
    }
    for (u32 i = 0; i < 2; i++) {
        u16 id = i == 0 ? 141 : 149;
        const struct apcie_ps_rec *rec = find_rec(b, id);
        u32 v;

        if (!rec || !rec->ps_addr)
            continue;
        if (!rd32(b, id, rec->ps_addr, &v))
            return b->status;
        line_word(&b->o, id, rec->ps_addr, v, "");
        reads++;
    }

    out_lit(&b->o, "pcipt-bringup: stage1 ps ");
    out_dec(&b->o, b->writes);
    out_lit(&b->o, " writes, ");
    out_dec(&b->o, reads);
    out_lit(&b->o, " words read back, active\n");
    return APCIE_BRINGUP_OK;
}

/* stage 0: pump the WU5-5 gP13 client with the caller's clock; its own bounds dominate (labels in the .h) */
static int stage0(struct bringup *b)
{
    struct apcie_smc_gp13 c;
    u32 t0 = b->io->now_ms(b->io->ctx);
    u32 now = t0;
    bool backstop = false;
    u8 st;

    apcie_smc_gp13_init(&c);
    if (apcie_smc_gp13_begin(&c, b->io->smc, t0))
        return APCIE_BRINGUP_BAD_IO;
    for (;;) {
        st = apcie_smc_gp13_step(&c, now);
        if (st == APCIE_GP13_DONE || st == APCIE_GP13_ERR)
            break;
        if (now - t0 > APCIE_BRINGUP_S0_BOUND_MS) { /* backstop only: the client self-bounds first */
            backstop = true;
            break;
        }
        b->io->delay_ms(b->io->ctx, APCIE_BRINGUP_S0_PUMP_MS);
        now = b->io->now_ms(b->io->ctx);
    }

    /* the WU5-5 line, exact, then the separate stage-0 result line */
    {
        char tmp[80];
        size_t n = apcie_smc_gp13_line(&c, tmp, sizeof tmp);

        out_mem(&b->o, tmp, n < sizeof(tmp) ? n : sizeof(tmp) - 1);
        out_ch(&b->o, '\n');
    }
    b->gp13 = (u8)apcie_smc_gp13_classify(&c, &b->p.fn_reset);
    if (st == APCIE_GP13_DONE && !backstop) {
        /* preserve the adopted session for stage 3: the window and the next free id (c.id is the
         * last used id, READ_KEY; stage 3 seeds its client and never re-claims: the latch stays taken) */
        b->smc_win = c.win;
        b->smc_next_id = (u8)((c.id + 1) & 15);
        b->s0_key_size = c.key_size;
        b->s0_class = b->gp13;
        b->s0_done = true;
        out_lit(&b->o, b->gp13 == APCIE_PWR_ON    ? "pcipt-bringup: stage0 gp13 on\n"
                       : b->gp13 == APCIE_PWR_OFF ? "pcipt-bringup: stage0 gp13 off\n"
                                                  : "pcipt-bringup: stage0 gp13 unknown\n");
    } else {
        out_lit(&b->o, "pcipt-bringup: stage0 gp13 error rc=");
        out_dec(&b->o, backstop ? APCIE_GP13_RC_TIMEOUT : apcie_smc_gp13_rc(&c));
        out_ch(&b->o, '\n');
    }
    /* ON/OFF/UNKNOWN is the launch decision's input (D1-7); it never fails the engine and never writes gP13 */
    return APCIE_BRINGUP_OK;
}

#ifdef PCIE_WLAN_PWR_LINK
/* the power-link experiment's stage 3 (plan 2026-11-15-wlan-power-link): the exact live ON write
 * once — WRITE_KEY ack rc=0 plus exactly one 100 ms delay (macOS powerOn's IOSleep(100)) sets
 * pwr. No READ_KEY/RW_KEY follows: the macOS write-ack is the SMC power witness (the 2M analysis
 * proved plain reads carry no information). Never an OFF write, no retry; a nonzero ack refuses
 * without undo. The admission and both PERST prechecks above are the unchanged 2L behavior. */
static int stage3_power(struct bringup *b, u32 key, u32 on)
{
    struct apcie_smc_pwr c;
    u32 t0, now;
    u8 st;

    c = (struct apcie_smc_pwr){0};
    if (apcie_smc_pwr_begin(&c, b->io->smc, b->smc_win, b->smc_next_id, key, on, true, false,
                            b->io->now_ms(b->io->ctx))) {
        out_lit(&b->o, "pcipt-bringup: stage3 refused: smc io incomplete\n");
        return APCIE_BRINGUP_REFUSED;
    }
    t0 = b->io->now_ms(b->io->ctx);
    now = t0;
    for (;;) {
        st = apcie_smc_pwr_step(&c, now);
        if (st == APCIE_PWR_DONE || st == APCIE_PWR_ERR)
            break;
        if (now - t0 > APCIE_BRINGUP_S3_BOUND_MS) /* backstop only: the client self-bounds first */
            break;
        b->io->delay_ms(b->io->ctx, APCIE_BRINGUP_S3_PUMP_MS);
        now = b->io->now_ms(b->io->ctx);
    }
    if (st != APCIE_PWR_DONE) {
        line_s3_none(&b->o, st == APCIE_PWR_ERR ? apcie_smc_pwr_rc(&c) : APCIE_PWR_RC_TIMEOUT);
        return APCIE_BRINGUP_REFUSED; /* the nack is never retried, the write never undone */
    }
    out_lit(&b->o, "pcipt-bringup: stage3 smc gP13 0x");
    out_hex8(&b->o, on);
    out_lit(&b->o, " rc=0\n"); /* the WRITE_KEY ack; no readback exists in this experiment */
    b->io->delay_ms(b->io->ctx, 100); /* the macOS IOSleep(100); pwr is set only after it */
    b->pwr = true;
    out_lit(&b->o, "pcipt-bringup: stage3 pwr ok\n");
    return APCIE_BRINGUP_OK;
}

/* ---- stage 4: the bounded macOS-like port sequence (plan 2026-11-15-wlan-power-link) ---- */

#define S4_POLL_US  10u     /* the per-poll wait, then one last read (the stage-1 discipline) */
#define S4_READY_US 250000u /* the READY poll bound (+0x804 bit0) */
#define S4_ACK_US   50000u  /* each refclk ACK poll bound (the PHY glue bits 2/3) */

/* one guarded stage-4 read; normal poll reads print nothing, fault/SError name the plain address */
static bool rd32s4(struct bringup *b, u64 pa, u32 *v)
{
    u64 x = 0, esr = 0;
    int rc = b->io->rd(b->io->ctx, pa, 4, &x, &esr);

    if (rc == 0) {
        *v = (u32)x;
        return true;
    }
    out_lit(&b->o, "pcipt-bringup: stage4 read 0x");
    out_hex(&b->o, pa);
    if (rc == 2) {
        out_lit(&b->o, " serror\n");
        b->status = APCIE_BRINGUP_SERROR;
    } else {
        out_lit(&b->o, " fault esr=0x");
        out_hex(&b->o, esr);
        out_ch(&b->o, '\n');
        b->status = APCIE_BRINGUP_FAULT;
    }
    return false;
}

/* one guarded stage-4 store; stage-4 port stores are logged but never counted in res.writes
 * (that stays the S1 PS store count); fault/SError stop the stage */
static bool wr32s4(struct bringup *b, u64 pa, u32 nw)
{
    u64 esr = 0;
    int rc = b->io->wr32(b->io->ctx, pa, nw, &esr);

    if (rc == 0)
        return true;
    out_lit(&b->o, "pcipt-bringup: stage4 write 0x");
    out_hex(&b->o, pa);
    if (rc == 2) {
        out_lit(&b->o, " serror\n");
        b->status = APCIE_BRINGUP_SERROR;
    } else {
        out_lit(&b->o, " fault esr=0x");
        out_hex(&b->o, esr);
        out_ch(&b->o, '\n');
        b->status = APCIE_BRINGUP_FAULT;
    }
    return false;
}

/* one stage-4 RMW: read first, then the store; the line logs old -> new */
static bool s4_rmw(struct bringup *b, u64 pa, u32 set, u32 clr, const char *what)
{
    u32 old, nw;

    if (!rd32s4(b, pa, &old))
        return false;
    nw = (old | set) & ~clr;
    out_lit(&b->o, "pcipt-bringup: stage4 ");
    out_lit(&b->o, what);
    out_lit(&b->o, " 0x");
    out_hex(&b->o, pa);
    out_lit(&b->o, " write 0x");
    out_hex8(&b->o, old);
    out_lit(&b->o, " -> 0x");
    out_hex8(&b->o, nw);
    out_ch(&b->o, '\n');
    return wr32s4(b, pa, nw);
}

/* one bounded stage-4 poll; a timeout is a stop (fail=true -> APCIE_BRINGUP_TIMEOUT) or, for the
 * link wait only, a reported non-failure (fail=false -> the caller keeps link=0) */
static bool s4_poll(struct bringup *b, u64 pa, u32 mask, u32 bound_us, const char *what, bool fail, u32 *last)
{
    u32 v = 0;

    for (u32 i = 0; i <= bound_us / S4_POLL_US; i++) {
        if (!rd32s4(b, pa, &v))
            return false;
        if (v & mask) {
            out_lit(&b->o, "pcipt-bringup: stage4 ");
            out_lit(&b->o, what);
            out_lit(&b->o, " ok after ");
            out_dec(&b->o, i * S4_POLL_US);
            out_lit(&b->o, " us = 0x");
            out_hex8(&b->o, v);
            out_ch(&b->o, '\n');
            *last = v;
            return true;
        }
        if (i < bound_us / S4_POLL_US)
            b->io->udelay(b->io->ctx, S4_POLL_US);
    }
    out_lit(&b->o, "pcipt-bringup: stage4 ");
    out_lit(&b->o, what);
    out_lit(&b->o, " not set after ");
    out_dec(&b->o, bound_us);
    out_lit(&b->o, " us = 0x");
    out_hex8(&b->o, v);
    out_ch(&b->o, '\n');
    *last = v;
    if (fail)
        b->status = APCIE_BRINGUP_TIMEOUT;
    return false;
}

/* stage 4: PERST release (pin 80, port +0x82c bit0), READY poll, +0x82c bit16 clear, the PHY
 * glue refclk request (bits 0,1,9,10 set, bit 4 clear), the refclk ACK polls, LTSSM start and
 * the LINKSTS poll. Ordered volatile writes only; every RMW reads first and stops on fault/
 * SError; no second LTSSM write, no PERST re-assert, no OFF write, no retry. A READY/refclk
 * timeout stops the sequence (status APCIE_BRINGUP_TIMEOUT, the writes already done stay on —
 * nothing is undone); a LINKSTS timeout is not an engine failure: PERST stays released, link
 * stays 0 and the exact final word is reported. */
static int stage4(struct bringup *b)
{
    u64 glue, len;
    u32 last, link_ms = b->p.ltssm_timeout_ms; /* the params reader defaults this to 100 */

    if (!b->port_base || !b->gpio_base)
        return APCIE_BRINGUP_REFUSED; /* cannot happen: stage 3's prechecks stored them */
    if (!s4_rmw(b, b->gpio_base + (u64)b->perst_pin * 4, 1, 0, "perst release"))
        return b->status;
    if (!s4_rmw(b, b->port_base + 0x82c, 1, 0, "port perst release"))
        return b->status;
    if (!s4_poll(b, b->port_base + 0x804, 1, S4_READY_US, "ready", true, &last))
        return b->status; /* READY timeout: no bit16 clear, no LTSSM start */
    if (!s4_rmw(b, b->port_base + 0x82c, 0, 0x10000, "port bit16 clear"))
        return b->status;
    if (b->io->reg_info(b->io->ctx, 2, &glue, &len) || !glue || (len && 0x10000 + 4 > len)) {
        out_lit(&b->o, "pcipt-bringup: stage4 refused: phy window unavailable\n");
        return APCIE_BRINGUP_REFUSED;
    }
    if (!s4_rmw(b, glue + 0x10000, 0x603, 0x10, "refclk request"))
        return b->status;
    if (!s4_poll(b, glue + 0x10000, 4, S4_ACK_US, "refclk ack2", true, &last))
        return b->status; /* refclk timeout: no LTSSM start */
    if (!s4_poll(b, glue + 0x10000, 8, S4_ACK_US, "refclk ack3", true, &last))
        return b->status;
    if (!s4_rmw(b, b->port_base + 0x80, 1, 0, "ltssm start"))
        return b->status;
    b->link = s4_poll(b, b->port_base + 0x208, 1, link_ms * 1000, "link", false, &last) ? 1 : 0;
    out_lit(&b->o, b->link ? "pcipt-bringup: stage4 pwr on link up\n"
                           : "pcipt-bringup: stage4 pwr on link down\n");
    return APCIE_BRINGUP_OK;
}
#endif /* PCIE_WLAN_PWR_LINK */

#ifdef PCIE_WLAN_GP13_RWPROBE
/* the 2M read-only RW_KEY query (plan 2026-11-15-wlan-2m-rw-query, review-adjusted): proves
 * whether t6050smc supports the gP13 query protocol without any power write. Window offset 0
 * receives CMD_INPUT only (no output-value semantics), one RW_KEY message runs at the adopted
 * next id, and the reply is decoded with SIZE [23:16] and WSIZE [31:24] checked independently
 * (0x0404 is valid). rc=0 plus a valid reply proves protocol support ONLY — never ON: res.gp13
 * keeps the stage-0 classification, so the launch/probe gates stay as stage 0 left them; no
 * 100 ms delay exists because no power write occurs; every failure refuses, no retry. */
static int stage3_rw_query(struct bringup *b, u32 key)
{
    struct apcie_smc_pwr c;
    u32 t0, now;
    u8 st;

    c = (struct apcie_smc_pwr){0};
    if (apcie_smc_pwr_rw_begin(&c, b->io->smc, b->smc_win, b->smc_next_id, key, APCIE_SMC_RW_CMD_INPUT,
                               b->io->now_ms(b->io->ctx))) {
        out_lit(&b->o, "pcipt-bringup: stage3 rw query refused: smc io incomplete\n");
        return APCIE_BRINGUP_REFUSED;
    }
    t0 = b->io->now_ms(b->io->ctx);
    now = t0;
    for (;;) {
        st = apcie_smc_pwr_step(&c, now);
        if (st == APCIE_PWR_DONE || st == APCIE_PWR_ERR)
            break;
        if (now - t0 > APCIE_BRINGUP_S3_BOUND_MS) /* backstop only: the client self-bounds first */
            break;
        b->io->delay_ms(b->io->ctx, APCIE_BRINGUP_S3_PUMP_MS);
        now = b->io->now_ms(b->io->ctx);
    }
    if (st != APCIE_PWR_DONE) {
        /* diagnostic only (stage3-2m-rc4-analysis step 1): the local rc plus the preserved
         * wire facts of the id-matched reply — the raw SMC result byte, WSIZE, SIZE, value —
         * so a firmware error classifies by the PROVEN printSMCResult table instead of a
         * guess; a timeout decodes nothing and prints zeros */
        out_lit(&b->o, "pcipt-bringup: stage3 rw query -> none rc=");
        out_dec(&b->o, st == APCIE_PWR_ERR ? apcie_smc_pwr_rc(&c) : APCIE_PWR_RC_TIMEOUT);
        out_lit(&b->o, " raw=0x");
        out_hex2(&b->o, apcie_smc_pwr_raw(&c));
        out_lit(&b->o, " wsize=");
        out_dec(&b->o, apcie_smc_pwr_wsize(&c));
        out_lit(&b->o, " size=");
        out_dec(&b->o, apcie_smc_pwr_size(&c));
        out_lit(&b->o, " value=0x");
        out_hex8(&b->o, apcie_smc_pwr_raw_value(&c));
        out_ch(&b->o, '\n');
        return APCIE_BRINGUP_REFUSED;
    }
    out_lit(&b->o, "pcipt-bringup: stage3 rw gP13=0x");
    out_hex8(&b->o, apcie_smc_pwr_value(&c));
    out_lit(&b->o, " rc=0\n");
    out_lit(&b->o, "pcipt-bringup: stage3 rw query: RW_KEY supported, module power not proven\n");
    return APCIE_BRINGUP_OK;
}
#endif /* PCIE_WLAN_GP13_RWPROBE */

/* stage 3: module power (plan WU5-3; the exact recon R5-Q3 order). Admitted only on a clean stage-0
 * DONE with key size 4 and the live pKW4 fn_reset record; both PERST pre-checks (the port +0x82c bit
 * and the fn_perst pin word output-low) read clean BEFORE any SMC write. Then the
 * seeded one-shot client: already-ON -> READ_KEY readback only; OFF/UNKNOWN -> the live on-value to
 * the shared window, WRITE_KEY size 4, the SMC result, then the readback. The readback must classify
 * ON; one delay_ms(100) follows on every pass (macOS powerOn's IOSleep(100), CEN 0xec3c). No MMIO
 * store exists in this stage and nothing is ever powered off; every failure refuses, no retry/undo. */
static int stage3(struct bringup *b)
{
    u64 base, len, gbase, glen;
    u32 w82c, pinw, key = 0, on = 0, pin;

    if (!b->s0_done) {
        out_lit(&b->o, "pcipt-bringup: stage3 refused: stage0 gP13 read incomplete\n");
        return APCIE_BRINGUP_REFUSED;
    }
    if (b->s0_key_size != 4) { /* U-R5-Q3-6: the record's 4-byte argument does not fit another size */
        out_lit(&b->o, "pcipt-bringup: stage3 refused: gP13 key size ");
        out_dec(&b->o, b->s0_key_size);
        out_lit(&b->o, " not 4\n");
        return APCIE_BRINGUP_REFUSED;
    }
    if (apcie_pkw4_value(&b->p.fn_reset, 1, &key, &on) || key != APCIE_SMC_KEY_GP13) {
        out_lit(&b->o, "pcipt-bringup: stage3 refused: function-reset is not a gP13 pKW4 record\n");
        return APCIE_BRINGUP_REFUSED;
    }

    /* pre-check 1: the port register +0x82c PERST bit 0 must read 0 (asserted) */
    if (b->io->reg_info(b->io->ctx, 16, &base, &len) || !base || (len && 0x82c + 4 > len)) {
        out_lit(&b->o, "pcipt-bringup: stage3 refused: port 16 window unavailable\n");
        return APCIE_BRINGUP_REFUSED;
    }
    b->port_base = base; /* the power-link experiment's stage 4 reuses the adopted window */
    if (!rd32s3(b, base + 0x82c, &w82c))
        return b->status;
    if (!apcie_pwr_perst_asserted(w82c)) {
        out_lit(&b->o, "pcipt-bringup: stage3 perst released: nothing written\n");
        return APCIE_BRINGUP_REFUSED;
    }

    /* pre-check 2: the live fn_perst pin word must read output-low (DATA b0 = 0, MODE b3:1 = 1) */
    if (!b->p.fn_perst.present || b->p.fn_perst.len != 16 || b->p.fn_perst.w[1] != APCIE_TAG_GPIO) {
        out_lit(&b->o, "pcipt-bringup: stage3 refused: function-perst is not a GPIO record\n");
        return APCIE_BRINGUP_REFUSED;
    }
    if (b->io->gpio_reg_info(b->io->ctx, 0, &gbase, &glen) || !gbase) {
        out_lit(&b->o, "pcipt-bringup: stage3 refused: gpio0 window unavailable\n");
        return APCIE_BRINGUP_REFUSED;
    }
    pin = b->p.fn_perst.w[2];
    if (glen && (u64)pin * 4 + 4 > glen) {
        out_lit(&b->o, "pcipt-bringup: stage3 refused: function-perst pin outside the gpio0 window\n");
        return APCIE_BRINGUP_REFUSED;
    }
    b->gpio_base = gbase; /* stage 4's PERST release reuses this window and pin */
    b->perst_pin = pin;
    if (!rd32s3(b, gbase + (u64)pin * 4, &pinw))
        return b->status;
    if (!apcie_pwr_pin80_output_low(pinw)) {
        out_lit(&b->o, "pcipt-bringup: stage3 perst pin not output-low: nothing written\n");
        return APCIE_BRINGUP_REFUSED;
    }

#if defined(PCIE_WLAN_PWR_LINK)
    /* the power-link experiment: the write-once power witness; the admission and both PERST
     * prechecks above are the unchanged 2L behavior */
    return stage3_power(b, key, on);
#elif defined(PCIE_WLAN_GP13_RWPROBE)
    /* the 2M experiment replaces the power write with the read-only query; the admission and
     * both PERST prechecks above are the unchanged 2L behavior */
    return stage3_rw_query(b, key);
#else
    struct apcie_smc_pwr c;
    bool do_write = b->s0_class != APCIE_PWR_ON;
    u32 t0, now;
    u8 st;

    if (!do_write)
        out_lit(&b->o, "pcipt-bringup: stage3 smc gP13 already on, no write\n");

    c = (struct apcie_smc_pwr){0};
    if (apcie_smc_pwr_begin(&c, b->io->smc, b->smc_win, b->smc_next_id, key, on, do_write, true,
                            b->io->now_ms(b->io->ctx))) {
        out_lit(&b->o, "pcipt-bringup: stage3 refused: smc io incomplete\n");
        return APCIE_BRINGUP_REFUSED;
    }
    t0 = b->io->now_ms(b->io->ctx);
    now = t0;
    for (;;) {
        st = apcie_smc_pwr_step(&c, now);
        if (st == APCIE_PWR_DONE || st == APCIE_PWR_ERR)
            break;
        if (now - t0 > APCIE_BRINGUP_S3_BOUND_MS) /* backstop only: the client self-bounds first */
            break;
        b->io->delay_ms(b->io->ctx, APCIE_BRINGUP_S3_PUMP_MS);
        now = b->io->now_ms(b->io->ctx);
    }
    if (st != APCIE_PWR_DONE) {
        line_s3_none(&b->o, st == APCIE_PWR_ERR ? apcie_smc_pwr_rc(&c) : APCIE_PWR_RC_TIMEOUT);
        return APCIE_BRINGUP_REFUSED;
    }

    /* res.gp13 becomes the FINAL classification (the readback): the launch/probe gates consume it */
    b->gp13 = (u8)apcie_pkw4_classify(&b->p.fn_reset, apcie_smc_pwr_value(&c), 4);
    if (b->gp13 != APCIE_PWR_ON) {
        line_s3_smc(&b->o, do_write, on, apcie_smc_pwr_value(&c), true);
        return APCIE_BRINGUP_REFUSED; /* a write that happened is never retried or undone */
    }
    line_s3_smc(&b->o, do_write, on, apcie_smc_pwr_value(&c), false);
    b->io->delay_ms(b->io->ctx, 100); /* recon R5-Q3 2.6 step 4: exactly one 100 ms wait, both paths */
    out_lit(&b->o, "pcipt-bringup: stage3 gp13 on\n");
    return APCIE_BRINGUP_OK;
#endif
}

size_t apcie_bringup_run(const struct apcie_bringup_io *io, u32 stage_max, char *buf, size_t cap,
                         struct apcie_bringup_res *res)
{
    struct bringup b;

    b.io = io;
    b.o.buf = buf;
    b.o.cap = cap;
    b.o.len = 0;
    b.nrecs = 0;
    b.nrows = 0;
    b.writes = 0;
    b.status = APCIE_BRINGUP_OK;
    b.stage = 0;
    b.gp13 = APCIE_PWR_UNKNOWN;
    b.smc_win = 0;
    b.smc_next_id = 0;
    b.s0_class = APCIE_PWR_UNKNOWN;
    b.s0_key_size = 0;
    b.s0_done = false;
    b.pwr = false;
    b.link = false;
    b.port_base = 0;
    b.gpio_base = 0;
    b.perst_pin = 0;
    for (u32 i = 0; i < BR_MAX_ROWS; i++)
        b.checked[i] = false;

    if (res)
        *res = (struct apcie_bringup_res){ APCIE_BRINGUP_OK, 0, APCIE_PWR_UNKNOWN, 0, 0, 0 };
    if (!buf || cap == 0) {
        if (res)
            res->status = APCIE_BRINGUP_BAD_IO;
        return 0;
    }
    if (!io || !io->smc || !io->smc->send || !io->smc->pop || !io->smc->key_info_size || !io->smc->claim ||
        !io->smc->win_wr32 || !io->now_ms || !io->delay_ms || !io->rd || !io->wr32 || !io->udelay ||
        !io->ps_info || !io->reg_info || !io->gpio_reg_info || !io->props || !io->props->getprop) {
        out_lit(&b.o, "pcipt-bringup: no io\n");
        b.status = APCIE_BRINGUP_BAD_IO;
        goto out;
    }
    if (cap < APCIE_BRINGUP_MIN_CAP) {
        out_lit(&b.o, "pcipt-bringup: reply room ");
        out_dec(&b.o, (u32)cap);
        out_lit(&b.o, " < ");
        out_dec(&b.o, APCIE_BRINGUP_MIN_CAP);
        out_lit(&b.o, ", nothing read or written\n");
        b.status = APCIE_BRINGUP_BAD_IO;
        goto out;
    }
    if (stage_max > APCIE_BRINGUP_STAGE_MAX)
        stage_max = APCIE_BRINGUP_STAGE_MAX;

    /* the ADT inputs: the pKW4 function-reset record of stage 0, the clock-gates of stage 1 */
    {
        int rc = apcie_t6050_params_read(io->props, &b.p);

        if (rc) {
            out_lit(&b.o, "pcipt-bringup: adt params error ");
            out_signed(&b.o, rc);
            out_ch(&b.o, '\n');
            b.status = APCIE_BRINGUP_BAD_PARAMS;
            goto out;
        }
    }

    b.status = stage0(&b);
    if (b.status != APCIE_BRINGUP_OK)
        goto out;

    if (stage_max >= 1) {
        b.stage = 1;
        b.status = stage1(&b);
        if (b.status != APCIE_BRINGUP_OK)
            goto out;
    }
    if (stage_max >= 2) {
        /* the controller rows of apcie_t6050_ctrl (plan WU5-12): the AUS5 read-and-skip branch,
         * `_apcieGPInit` and the RC enable over the same guarded io seams; the lines append to
         * the stage-1 reply. Stage-2 MMIO stores are counted by the controller's own summary
         * line, never in res->writes (that stays the S1 PS store count). */
        b.stage = 2;
        b.status = apcie_t6050_ctrl_run(b.io, &b.p, b.o.buf, b.o.cap, &b.o.len, NULL);
        if (b.status != APCIE_BRINGUP_OK)
            goto out;
    }
    if (stage_max >= 3) {
        /* module power (plan WU5-3, the apcie_smc_pwr client): the gP13 WRITE_KEY/readback over the
         * stage-0 adopted session; PERST asserted + the pin output-low precede any SMC write; one
         * 100 ms delay on a pass; res.gp13 becomes the final readback classification */
        b.stage = 3;
        b.status = stage3(&b);
        if (b.status != APCIE_BRINGUP_OK)
            goto out;
    }
    if (stage_max >= 4) {
#ifdef PCIE_WLAN_PWR_LINK
        /* the bounded macOS-like port sequence of the power-link experiment */
        b.stage = 4;
        b.status = stage4(&b);
        if (b.status != APCIE_BRINGUP_OK)
            goto out;
#else
        /* stages 4..6 stop at the first unavailable dependency; no speculative rows */
        b.stage = 4;
        out_refusal(&b.o, 4);
        out_ch(&b.o, '\n');
        b.status = APCIE_BRINGUP_REFUSED;
        goto out;
#endif
    }
    if (stage_max >= 5) {
        b.stage = 5;
        out_refusal(&b.o, 5);
        out_ch(&b.o, '\n');
        b.status = APCIE_BRINGUP_REFUSED;
        goto out;
    }
    if (stage_max >= 6) {
        b.stage = 6;
        out_refusal(&b.o, 6);
        out_ch(&b.o, '\n');
        b.status = APCIE_BRINGUP_REFUSED;
        goto out;
    }
out:
    if (res) {
        res->status = b.status;
        res->stage = b.stage;
        res->gp13 = b.gp13;
        res->writes = b.writes;
        res->pwr = b.pwr ? 1 : 0;
        res->link = b.link ? 1 : 0;
    }
    return out_finish(&b.o);
}
