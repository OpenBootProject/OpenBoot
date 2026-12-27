/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dcpx_el2.c (OB_DCPX=1): see dcpx_el2.h. Every access of the dcpext sessions goes through g_rd32 / g_wr32 / g_rd64 / g_wr64 below, each
 * of which asks the allow table first; the one other register read of this file is the AIC line state of U5 (u5_line_level, read only). */
#include "dcpx/dcpx_el2.h"
#include "dcpx/dcpx_sess.h"
#include "dcpx_allow.h" /* the SoC allow table (src/soc/<soc>/, on the include path by the Makefile) */
#include "adt.h"
#include "aic.h"
#include "dcp_zc.h"
#include "el2_stage2.h"
#include "errno.h"
#include "exception.h"
#include "heap_holes.h"
#include "malloc.h"
#include "memory.h"
#include "string.h"
#include "utils.h"
#include "vsprintf.h"

#define ASC_I2A_CTL 0x8114u
#define MB_EMPTY    BIT(17)
#define NS(ticks)   ticks_to_usecs((u64)(ticks) * 1000)

/* the I2A mailbox line of each instance (ADT interrupts cell 2, W0 U5): inferred from the internal dcp's rule, confirmed by U5's counts
 * (2026-12-26, dcpext0: 463592 visits with a message, the line high in all of them); consumed with OB_DCPX_IRQ, else only counted */
static const u32 i2a_vec[DCPX_NSESS] = {0x466, 0x4ae, 0x4f6, 0x53e};

struct es {
    spinlock_t lock;
    bool gate_run, attaching, dead;
    u64 t_revive_us;         /* the last try to take a dead session up again, 0 = none */
    int gate;
    u32 attach_ms;
    struct dcpx_svc_sess ss; /* the handler ctx: the W1 counters (ss.cnt), the DPX link and the forward queue */
    u32 logged_stage;        /* the link stage the ring has been told about */
    struct {                 /* a forwarded call's answer, sent by the tick (dcpx_call_finish) */
        bool valid, timed;   /* timed: t_us is the push time of the call (an answer made by the expiry has none) */
        u32 id, rc;
        u64 val, t_us;
    } fin;
    u32 fin_lost;
    bool pend_timed;         /* set around a REPLY: the head's push time for the answer that dcpx_fwd_reply hands to fwd_answer */
    u64 pend_t_us;
    u64 fin_last_us, fin_max_us; /* push -> the answer sent to the DCP (U11: round trip through the guest and the tick) */
    u32 defer_seen;              /* dcpx_info.defer_busy as of the last visit */
    u32 u5_vec, u5_samples, u5_hi_msg, u5_lo_msg, u5_hi_empty;
    /* W2c: the mode machine (iBoot interface on disp0-service), driven by tick_mode under the session lock */
    struct dcpx_mode_m mm;
    bool auto_done;          /* the machine was started for this LINKED edge (cleared when the link leaves LINKED) */
    u32 mm_logged;           /* the machine's stage the ring has been told about */
    u64 t_bind_us, t_link_us, t_mode_us, t_rate0_us; /* us on now_us(): the bind, the LINKED edge, SET_MODE answered rc 0, the last forwarded SetLinkRate 0 answered rc 0 (0 = none since the bind) */
    /* W3 A4: the display's flip state (the internal panel's flip core reused, home = slot 7), the map / unmap job and the guest's SET_MODE request */
    struct dcpx_xf x;
    u32 ev_word;             /* dcpx_svc_ev_word as of the last visit: a change notes DISPLAY_EV */
#ifdef OB_DCPX_LAB_E1
    u32 e1_jst;              /* OB_DCPX_LAB_E1: the map job stage the timestamp ring has been told about */
#endif
#ifdef OB_DCPX_EDID
    struct {                 /* OB_DCPX_EDID: the one CopyEDID of this session (tick_edid) */
        u8 st, tries;        /* 0 idle (post next), 1 posted, 2 done, 3 given up */
        bool nosvc_logged;
        u64 t_post_us;
    } ed;
#endif
    u32 irq_takes, irq_parked, kicks; /* OB_DCPX_IRQ; the first two atomic: counted without the lock */
    bool irq_storm;
    struct dcpf_storm storm;
    u32 x_busy;              /* flip ops answered DCPF_E_BUSY because the session lock was held (atomic: counted without the lock) */
};

static struct es es[DCPX_NSESS];
static struct dcpx_sched sched;
static spinlock_t sched_lock = SPINLOCK_INIT;
static u32 sched_busy, g_refused, g_dpx_busy;
static u64 pub_mode[DCPX_NSESS];  /* W3: w | h << 16 | hz << 32 | stage << 48 of the mode machine, stored (release) by tick_mode, loaded without the lock: no torn w / h */
static u32 pub_gen[DCPX_NSESS];   /* W3: SET edges of the machine */
static u32 dev_mask, dev_armed;   /* W3: DISPLAY_EV (display 0 op 14): bit d = display d changed, the guest's arm flag; the tick returns DCPX_TICK_EV on a 0 -> non-zero edge of a armed mask */
static u32 hot_mask;              /* W3 A4: bit i = session i has work for the next visit (a job, a swap, a mode post): the scheduler tries those first */
/* W3 A4: the MAP rule's inputs, copied by dcpx_el2_hide_prepare: forbid[0] = the guest's window, the rest = EL2's own ranges (uefi_launch.c dcpx_launch_hide) */
#define EL2R_MAX 32
static struct dcpx_range g_gwin, g_el2r[EL2R_MAX];
static u32 g_el2r_n;
static bool g_rule_ok;
static u32 pub_bound[DCPX_NSESS]; /* bit 0 bound | port << 8 | dpin << 16, written under the session lock, read without it */
static u64 g_refused_pa;
static u32 usable_mask; /* bit i: attached and not dead */
/* W2b: the DP event line. dp_ports bit p = port p has a DP line (set once before the guest runs); dp_pend[p] bit d = a forwarded call is queued on display d
 * (1..4) or its link stage changed since the last ACK of that port. This file never touches the vGIC: the tick returns the ports to raise and el2_guest.c
 * raises the line and lowers it on the ACK (the vGIC lock is a waiting lock). */
static u32 dp_ports;
static u32 dp_pend[4], dp_raised[4], dp_acked[4];
static bool g_guarded;  /* pre-launch, main core: a faulting read is caught (exc_guard is one global, so never from a tick) */
static bool g_done;
static struct dcpx_hide_plan g_plan;
static bool g_plan_ok;

/* ---- the allow-checked accessors ---- */

static int check(u64 pa, u64 len, unsigned acc)
{
    int rc = dcpx_access_check(pa, len, acc, NULL);

    if (rc) {
        __atomic_fetch_add(&g_refused, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&g_refused_pa, pa, __ATOMIC_RELAXED);
    }
    return rc;
}

static int g_rd32(u64 pa, u32 *v)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;
    u32 x;

    if (!g_guarded) {
        *v = read32(pa);
        return 0;
    }
    exc_guard = GUARD_SKIP | GUARD_SILENT;
    x = read32(pa);
    sysop("dsb sy");
    sysop("isb");
    exc_guard = saved;
    if (exc_count != before)
        return -1;
    *v = x;
    return 0;
}

static int g_wr32(u64 pa, u32 v)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;

    if (!g_guarded) {
        write32(pa, v);
        return 0;
    }
    exc_guard = GUARD_SKIP | GUARD_SILENT;
    write32(pa, v);
    sysop("dsb sy");
    sysop("isb");
    exc_guard = saved;
    return exc_count != before ? -1 : 0;
}

static int g_rd64(u64 pa, u64 *v)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;
    u64 x;

    if (!g_guarded) {
        *v = read64(pa);
        return 0;
    }
    exc_guard = GUARD_SKIP | GUARD_SILENT;
    x = read64(pa);
    sysop("dsb sy");
    sysop("isb");
    exc_guard = saved;
    if (exc_count != before)
        return -1;
    *v = x;
    return 0;
}

static int g_wr64(u64 pa, u64 v)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;

    if (!g_guarded) {
        write64(pa, v);
        return 0;
    }
    exc_guard = GUARD_SKIP | GUARD_SILENT;
    write64(pa, v);
    sysop("dsb sy");
    sysop("isb");
    exc_guard = saved;
    return exc_count != before ? -1 : 0;
}

/* The one DRAM read of the hide plan's table walk: an iBoot table word. Not an MMIO read, so it does not go through the allow table; it refuses
 * every address outside DRAM before it reads (check_dcpx_hide.sh pins that), and is guarded like the others while g_guarded. */
static int dram_rd64(void *ctx, u64 pa, u64 *v)
{
    (void)ctx;
    if ((pa & 7) || !el2_s2_in_dram(pa) || !el2_s2_in_dram(pa + 7))
        return -1;
    return g_rd64(pa, v);
}

static int dpx_rd32(u64 pa, u32 *v)
{
    if (check(pa, 4, TBSVC_ACC_R))
        return -1;
    return g_rd32(pa, v);
}

static int dpx_wr32(u64 pa, u32 v)
{
    if (check(pa, 4, TBSVC_ACC_W))
        return -1;
    return g_wr32(pa, v);
}

static int dpx_rd64(u64 pa, u64 *v)
{
    if (check(pa, 8, TBSVC_ACC_R))
        return -1;
    return g_rd64(pa, v);
}

static int dpx_wr64(u64 pa, u64 v)
{
    if (check(pa, 8, TBSVC_ACC_W))
        return -1;
    return g_wr64(pa, v);
}

/* one io per instance: the bases are the table's, dcpx.c compares them with the ADT again */
#define IO {dpx_rd32, dpx_wr32, dpx_rd64, dpx_wr64, NULL, 0x0, 0x0, 0x0, "dart,t8110"}
static struct dcpx_io io[DCPX_NSESS] = {IO, IO, IO, IO};

static const struct dcpx_handler handler[DCPX_NSESS] = {
    {&es[0].ss, dcpx_svc_sess_on_call, dcpx_svc_sess_on_syslog},
    {&es[1].ss, dcpx_svc_sess_on_call, dcpx_svc_sess_on_syslog},
    {&es[2].ss, dcpx_svc_sess_on_call, dcpx_svc_sess_on_syslog},
    {&es[3].ss, dcpx_svc_sess_on_call, dcpx_svc_sess_on_syslog},
};

/* the answer of a forwarded call (W2b): kept for the tick, which sends it with dcpx_call_finish. One deferred call exists at a time in dcpx.c, so one slot;
 * a second answer is counted, not kept. Called under the session lock, from a REPLY (pend_* = the call's push time) or from the expiry (none). */
static void fwd_answer(void *ctx, u32 id, u32 rc, u64 val)
{
    struct es *e = ctx;

    if (e->fin.valid) {
        e->fin_lost++;
        return;
    }
    e->fin.id = id;
    e->fin.rc = rc;
    e->fin.val = val;
    e->fin.timed = e->pend_timed;
    e->fin.t_us = e->pend_t_us;
    e->fin.valid = true;
}

static u64 now_us(void)
{
    return ticks_to_usecs(get_ticks());
}

/* one line into the session's quiet ring (the caller holds the session lock: the service writes the same ring) */
static void __attribute__((format(printf, 2, 3))) rl(unsigned n, const char *fmt, ...)
{
    char b[DCPX_LRING_LEN];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    dcpx_lring_put(&dcpx_sess(n)->z.lring, b);
}

static const char *op_name(u32 op)
{
    switch (op) {
        case DCPX_AP_VALIDATE: return "validate";
        case DCPX_AP_CONNECT_TO: return "connectTo";
        case DCPX_AP_DISPLAY_REQUEST: return "displayRequest";
        case DCPX_AP_DISPLAY_RELEASE: return "displayRelease";
        case DCPX_AP_HPD: return "hpd";
        default: return "op";
    }
}

/* publish the bound word and tell the ring about a stage change (session lock held) */
static void link_sync(unsigned n)
{
    struct es *e = &es[n];
    const struct dcpx_link *l = &e->ss.link;
    /* DP_CLK reads this word to allow a non-zero rate: only a live link counts, not a failed one and not a dead session */
    bool live = dcpx_link_live(l, e->dead || dcpx_crashed(dcpx_sess(n)));

    __atomic_store_n(&pub_bound[n], live ? 1u | l->port << 8 | l->k << 16 : 0u, __ATOMIC_RELEASE);
    if (l->stage == e->logged_stage)
        return;
    e->logged_stage = l->stage;
    if (l->stage == DCPX_LK_LINKING)
        rl(n, "d=%u first call 0x%x after %lu us", n + 1, l->norder ? l->order[0] : 0, l->first_call_us);
    if (l->stage == DCPX_LK_FAILED)
        rl(n, "d=%u fail stage=%s", n + 1, dcpx_link_fail_name(l->fail));
    if (l->stage == DCPX_LK_LINKED) {
        const struct dcpx_lstate *ls = &e->ss.ls;

        u64 after = ls->t_linked_us > l->t_act_us ? ls->t_linked_us - l->t_act_us : 0;

        e->t_link_us = now_us();

        if (ls->train_by_hpd)
            rl(n, "d=%u linked train=hpd-asserted rate=0x%x lanes=%u us_after_activate=%lu", n + 1, ls->rate, ls->lanes, after);
        else
            rl(n, "d=%u linked train=ret=0x%x rate=0x%x lanes=%u us_after_activate=%lu", n + 1, ls->train_ret, ls->rate, ls->lanes, after);
    }
    rl(n, "d=%u stage %s", n + 1, dcpx_link_stage_name(l->stage));
}

bool dcpx_el2_dpx_bound(unsigned port, unsigned k)
{
    for (unsigned i = 0; i < DCPX_NSESS; i++) {
        u32 w = __atomic_load_n(&pub_bound[i], __ATOMIC_ACQUIRE);

        if ((w & 1) && ((w >> 8) & 0xff) == port && ((w >> 16) & 0xff) == k)
            return true;
    }
    return false;
}

/* ---- the pools (R-D5) ---- */

u32 dcpx_el2_pool_count(void)
{
    u32 n = 0;

    for (unsigned i = 0; i < DCPX_NSESS; i++)
        n += dcpx_pool_given(dcpx_sess(i)) != 0;
    return n;
}

bool dcpx_el2_pool(unsigned n, u64 *base, u64 *size)
{
    struct dcpx_sess *s = dcpx_sess(n);

    if (!s || !dcpx_pool_given(s))
        return false;
    *base = dcpx_pool_given(s);
    *size = DCPX_POOL_SIZE;
    return true;
}

int dcpx_el2_reserve(u64 win_base, u64 win_size)
{
    (void)win_size;
    for (unsigned i = 0; i < DCPX_NSESS; i++) {
        struct dcpx_sess *s = dcpx_sess(i);
        u64 have = dcpx_pool_given(s);
        void *p;

        /* A pool kept from an earlier prepare must also be clear of this window: its base may have moved. A session that attached keeps its pool, so
         * a pool that no longer fits cannot be replaced: the launch is refused. */
        if (have && el2_s2_pool_fits(have, DCPX_POOL_SIZE, win_base, (u64)(uintptr_t)_base, (u64)(_end - _base)))
            continue;
        if (!have && g_done)
            continue; /* the attach of this boot is over: a later prepare needs no pool for a session that has none */
        if (have) {
            if (dcpx_info(s)->attach_rc != 1) {
                printf("dcpx: pool %u at 0x%lx no longer fits the window: launch refused\n", i, have);
                return -ENOMEM;
            }
            free((void *)(uintptr_t)have);
            dcpx_pool_give(s, NULL);
        }
        /* dlmalloc panics rather than return NULL and heapblock moves a block past the holes without an error, so the address is checked */
        p = memalign(DCPX_POOL_ALIGN, DCPX_POOL_SIZE);
        if (!p || ((u64)(uintptr_t)p & (DCPX_POOL_ALIGN - 1)) ||
            !el2_s2_pool_fits((u64)(uintptr_t)p, DCPX_POOL_SIZE, win_base, (u64)(uintptr_t)_base, (u64)(_end - _base)) ||
            heap_holes_skip((uintptr_t)p, DCPX_POOL_SIZE, DCPX_POOL_ALIGN) != (uintptr_t)p) {
            printf("dcpx: pool %u (4 MiB) at 0x%lx is not usable: no pool, this display stays absent\n", i, (u64)(uintptr_t)p); /* the attach refuses a session without a pool */
            if (p)
                free(p);
            continue;
        }
        dcpx_pool_give(s, p);
    }
    return 0;
}

/* ---- U5: the inferred I2A line, sampled, never consumed ---- */

/* the level of AIC vector v at its input (HW_STATE, read only: the word that follows MASK_CLR, as dcp_zc.c reads it); -1 when it cannot be read */
static int u5_line_level(u32 v)
{
    u64 hw;
    u32 w;

    if (!aic || aic->version < 2 || aic->regs.mask_clr <= aic->regs.mask_set || v >= aic->max_irq)
        return -1;
    hw = aic->base + aic->regs.mask_clr + (aic->regs.mask_clr - aic->regs.mask_set);
    w = read32(hw + 4 * (u64)(v >> 5));
    return (int)((w >> (v & 31)) & 1u);
}

static void u5_sample(unsigned n)
{
    struct es *e = &es[n];
    const struct dcpx_allow_inst *in = dcpx_allow_inst(n);
    u32 ctl;
    int hi;

    if (!e->u5_vec || !in || dpx_rd32(in->asc + ASC_I2A_CTL, &ctl))
        return;
    hi = u5_line_level(e->u5_vec);
    if (hi < 0)
        return;
    e->u5_samples++;
    if (ctl & MB_EMPTY)
        e->u5_hi_empty += hi;
    else if (hi)
        e->u5_hi_msg++;
    else
        e->u5_lo_msg++;
}

/* the ADT's interrupts cell 2 of dcpext<n> must be the inferred line, else this session is not sampled */
static u32 u5_vec_of(unsigned n)
{
    struct dcpx_sess *s = dcpx_sess(n);
    int node = adt_path_offset(adt, s->p_asc);
    u32 len = 0;
    const u32 *c;

    if (node < 0)
        return 0;
    c = adt_getprop(adt, node, "interrupts", &len);
    if (!c || len < 3 * sizeof(u32) || c[2] != i2a_vec[n])
        return 0;
    return i2a_vec[n];
}

/* ---- attach, before the launch ---- */

static int adt_reg0(const char *path, u64 *base)
{
    int pathv[8];
    u64 size;

    if (adt_path_offset_trace(adt, path, pathv) < 0)
        return -1;
    return adt_get_reg(adt, pathv, "reg", 0, base, &size);
}

/* the checks and the read-only gate of one dcpext: true = it may be attached. Nothing is written. */
static bool gate_one(unsigned n)
{
    struct dcpx_sess *s = dcpx_sess(n);
    const struct dcpx_allow_inst *in = dcpx_allow_inst(n);
    struct es *e = &es[n];
    struct dcpx_gate_in g = {.read_ok = true};
    u64 asc = 0, dd = 0, ds = 0;

    e->gate = -1;
    dcpx_svc_sess_init(&e->ss, fwd_answer, e);
    if (adt_reg0(s->p_asc, &asc) < 0 || adt_reg0(s->p_dcp_dart, &dd) < 0 || adt_reg0(s->p_disp_dart, &ds) < 0 ||
        !dcpx_allow_adt_ok(n, asc, dd, ds)) {
        printf("dcpx: dcpext%u refused: the ADT reg[0] (asc 0x%lx dart-dcp 0x%lx dart-disp 0x%lx) is not the table's\n", n, asc, dd, ds);
        e->gate = DCPX_GATE_READ;
        return false;
    }
    if (!dcpx_pool_given(s)) {
        printf("dcpx: dcpext%u refused: no reserved pool\n", n);
        e->gate = DCPX_GATE_READ;
        return false;
    }
    io[n].asc_reg0 = in->asc;
    io[n].dart_dcp = in->dart_dcp;
    io[n].dart_disp = in->dart_disp;
    /* the read-only gate: nothing is written before it passes */
    if (dpx_rd32(in->ps_sys, &g.ps_sys) || dpx_rd32(in->ps_fe, &g.ps_fe) || dpx_rd32(in->asc + 0x44, &g.cpu_control) ||
        dpx_rd32(in->dart_dcp + 0x200, &g.protect_dcp) || dpx_rd32(in->dart_dcp + 0xc00, &g.en_dcp) || dpx_rd32(in->dart_dcp + 0x145c, &g.ttbr_dcp23) ||
        dpx_rd32(in->dart_disp + 0x1400, &g.ttbr_disp0))
        g.read_ok = false;
    e->gate = (int)dcpx_gate_check(&g);
    e->gate_run = true;
    if (e->gate != DCPX_GATE_OK) {
        printf("dcpx: dcpext%u gate refused (%s) ps %08x/%08x run %08x protect %08x en %08x ttbr %08x/%08x\n", n, dcpx_gate_name((u32)e->gate), g.ps_sys,
               g.ps_fe, g.cpu_control, g.protect_dcp, g.en_dcp, g.ttbr_dcp23, g.ttbr_disp0);
        return false;
    }
    printf("dcpx: dcpext%u gate ok\n", n);
    return true;
}

static void attach_one(unsigned n, u32 budget_ms)
{
    struct dcpx_sess *s = dcpx_sess(n);
    struct es *e = &es[n];
    const struct dcpx_info *inf;
    u64 t0;
    int rc;

    e->u5_vec = u5_vec_of(n);
    e->attaching = true;
    t0 = get_ticks();
    rc = dcpx_attach_within(s, &io[n], &handler[n], DCPX_F_NOWAIT, budget_ms);
    e->attaching = false;
    dcpx_slots_set(s, e->x.slots.admitted, DCPF_SLOTS); /* the third map bound reads the glue's array; it is changed under the session lock only */
    if (!rc)
        dcpx_slot_window_probe(s); /* U-b: read-only walk of both DARTs over the slot IOVA window */
    e->attach_ms = (u32)(ticks_to_usecs(get_ticks() - t0) / 1000);
    inf = dcpx_info(s);
    printf("dcpx: dcpext%u attach rc=%d step=%d ms=%u port_ep 0x%x disp_ep 0x%x pool 0x%lx tables %u latched=%u%s\n", n, rc, rc < 0 ? -rc : 0, e->attach_ms,
           inf->port_ep, inf->disp_ep, inf->pool, inf->tables, s->z.latched, rc ? "" : " ok");
    if (!rc)
        printf("dcpx: dcpext%u slot window free dcp=%u disp=%u\n", n, inf->slot_win & 1u, (inf->slot_win >> 1) & 1u);
    if (!rc) {
        __atomic_fetch_or(&usable_mask, 1u << n, __ATOMIC_RELEASE);
    } else {
        e->dead = true;
    }
}

static int hide_build(const struct dcpx_range *forbid, u32 nforbid, bool verbose, u32 latched);

/* this dcpext stays absent for the whole boot: never attached, nothing of it is mapped, the guest's PROBE says so */
static void leave_out(unsigned n, const char *why)
{
    printf("dcpx: dcpext%u left out: %s; the boot goes on without its display\n", n, why);
    es[n].gate = DCPX_GATE_READ;
}

/* An external display is never worth the boot: a session that attached cannot be taken back (its DMA must be hidden, or the launch is refused), so whether the hide plan can hold the
 * sessions is asked of iBoot's tables first, with nothing written; when it cannot, none is attached and the launch goes on. The plan proper is still built from what really latched. */
void dcpx_el2_attach_all(const struct dcpx_range *forbid, int nforbid)
{
    u32 ok = 0, spent = 0;

    if (g_done)
        return;
    g_done = true;
    g_guarded = true;
    for (unsigned n = 0; n < DCPX_NSESS; n++)
        if (gate_one(n))
            ok |= 1u << n;
    if (ok && (nforbid < 1 || hide_build(forbid, (u32)nforbid, false, ok) < 0)) {
        for (unsigned n = 0; n < DCPX_NSESS; n++)
            if (ok & (1u << n))
                leave_out(n, "its hide plan would not be complete");
        ok = 0;
        for (unsigned n = 0; n < DCPX_NSESS; n++) { /* nothing is mapped into the pools: back to the heap, so that the launch has nothing of ours to hide */
            struct dcpx_sess *s = dcpx_sess(n);
            void *p = (void *)(uintptr_t)dcpx_pool_given(s);

            dcpx_pool_give(s, NULL);
            free(p);
        }
    }
    g_plan_ok = false; /* a trial, never the plan of a launch */
    g_guarded = true;  /* hide_build leaves it off */
    for (unsigned n = 0; n < DCPX_NSESS; n++) {
        u32 ms = dcpx_attach_budget_ms(spent);

        if (!(ok & (1u << n)))
            continue;
        if (!ms) {
            leave_out(n, "the attaches before it used up the time");
            continue;
        }
        attach_one(n, ms);
        spent += es[n].attach_ms;
    }
    g_guarded = false;
    printf("dcpx: attach_all: %u of %u sessions up, mask 0x%x, %u ms\n", __builtin_popcount(usable_mask), DCPX_NSESS, usable_mask, spent);
}

/* ---- the tick ---- */

static bool trylock_cb(void *ctx, unsigned i)
{
    (void)ctx;
    return spin_trylock(&es[i].lock);
}

/* One link action of the session just served (lock held; the place that posts or finishes a port call): the forwarded answer, the forward expiry, then
 * the result of the outstanding post or the next post due. Nothing here prints, waits or touches MMIO. Returns true when it sent or took a message
 * (a finished call, a post, a result): the visit's one action, so tick_mode then leaves the iBoot interface alone until the next visit. */
static bool tick_link(unsigned n, struct dcpx_sess *s, u64 now)
{
    bool acted = false;

    struct es *e = &es[n];
    struct dcpx_link *l = &e->ss.link;
    u32 op, reason = 0;
    u64 word;
    int hpd;

    if (e->fin.valid) {
        struct dcpx_answer a = {.retcode = e->fin.rc, .value = e->fin.val};
        bool held = dcpx_call_finish(s, &a) == -DCPX_R_BUSY; /* no room for the reply yet: the answer is kept for the next visit */

        e->fin.valid = held;
        acted = true;
        if (e->fin.timed && !held) {
            u64 us = now > e->fin.t_us ? now - e->fin.t_us : 0;

            e->fin_last_us = us;
            if (us > e->fin_max_us)
                e->fin_max_us = us;
            rl(n, "d=%u fin %s us=%lu", n + 1, dcpx_call_name(e->fin.id), us);
        }
    }
    dcpx_fwd_expire(&e->ss.fwd, now);
    if (!l->bound)
        return acted;
    if (l->posted_op) {
        op = l->posted_op;
        if (dcpx_port_result(s, &reason) == 0) {
            acted = true;
            rl(n, "d=%u %s rc=%d us=%lu", n + 1, op_name(op), (int)reason, now - l->post_at_us);
            dcpx_link_on_result(l, op, (int)reason, now);
        } else {
            dcpx_link_next(l, now, &op, &word, &hpd); /* the failure bound of the reply, no post */
            if (dcpx_link_take_abandon(l)) /* gave up on the post: free the endpoint, or every later post is R_BUSY */
                dcpx_port_abandon(s);
        }
    } else if (dcpx_link_next(l, now, &op, &word, &hpd)) {
        u32 rc = dcpx_port_post(s, op, word, hpd);

        acted = true;
        if (rc) {
            rl(n, "d=%u %s post failed rc=%u", n + 1, op_name(op), rc);
            dcpx_link_on_result(l, op, (int)rc, now);
        }
    }
    return acted;
}

/* ms since the bind of a time on now_us() (0 when it has not happened) */
static u32 ms_since_bind(const struct es *e, u64 t)
{
    return t && t >= e->t_bind_us ? (u32)((t - e->t_bind_us) / 1000) + 1 : 0; /* +1: 0 stays "never" */
}

/* the ring lines of a machine's end: SET (the SET_MODE reply) or FAILED, once per edge */
static void mode_log(unsigned n, struct es *e, u64 now)
{
    const struct dcpx_mode_m *m = &e->mm;
    u32 ms = (u32)((now - e->t_bind_us) / 1000);

    if (m->stage == e->mm_logged)
        return;
    e->mm_logged = m->stage;
    if (m->stage == DCPX_MM_SET) {
        e->t_mode_us = m->t_set_us;
        rl(n, "d=%u set_mode rc=0 idx=%u %ux%u@%u ms=%u hpd=%d", n + 1, m->picked, m->w, m->h, m->hz, ms, m->hpd);
    } else if (m->stage == DCPX_MM_FAILED) {
        if (m->fail_stage == DCPX_MM_MODE)
            rl(n, "d=%u set_mode rc=%d idx=%u %ux%u@%u ms=%u", n + 1, m->rc ? m->rc : -1, m->picked, m->w, m->h, m->hz, ms);
        rl(n, "d=%u mode failed stage=%s why=%s rc=%d ms=%u", n + 1, dcpx_mm_stage_name(m->fail_stage), dcpx_mm_why_name(m->why), m->rc, ms);
    }
}

/* The mode machine of the session just served (lock held; the only other place that posts on the iBoot interface): drop it when the link left LINKED, start
 * it once per LINKED edge (OB_DCPX_AUTOMODE only), then take the result of the outstanding post or post the next step, one action per visit and none when
 * tick_link acted. HPD 0 is normal under OpenBoot: the machine is started with flags 0, so the value is logged only. Nothing here prints, waits, allocates or
 * touches MMIO. */
/* W3 A1: publish the mode machine for the lock-free reads (view_of): stage, and the SET mode with it; the SET edges are counted (PROBE x5) */
static void publish_mode(unsigned n, const struct es *e)
{
    const struct dcpx_mode_m *m = &e->mm;
    u64 pm = (u64)m->stage << 48;

    if (m->stage == DCPX_MM_SET)
        pm |= (u64)(m->w & 0xffff) | ((u64)(m->h & 0xffff) << 16) | ((u64)(m->hz & 0xffff) << 32);
    if ((__atomic_exchange_n(&pub_mode[n], pm, __ATOMIC_ACQ_REL) >> 48) != m->stage && m->stage == DCPX_MM_SET)
        __atomic_fetch_add(&pub_gen[n], 1, __ATOMIC_RELAXED);
}

/* the turn of session n for the guest's SET_MODE (dcpx_mode_turn). The others' words are read without their locks, as the start by itself below does */
static bool mode_turn(unsigned n)
{
    struct dcpx_mode_peer p[DCPX_NSESS];

    for (unsigned j = 0; j < DCPX_NSESS; j++) {
        const struct es *o = &es[j];

        p[j].linked = o->ss.link.bound && o->ss.link.stage == DCPX_LK_LINKED && !o->dead;
#ifdef OB_DCPX_AUTOMODE
        p[j].auto_due = !o->auto_done;
#else
        p[j].auto_due = false;
#endif
        p[j].req = o->x.req_valid;
        p[j].mm_stage = o->mm.stage;
    }
    return dcpx_mode_turn(p, n);
}

static bool tick_mode(unsigned n, struct dcpx_sess *s, u64 now, bool acted)
{
    struct es *e = &es[n];
    const struct dcpx_link *l = &e->ss.link;
    struct dcpx_mode_m *m = &e->mm;
    u8 body[DCPX_MODE_BODY];
    u32 op, blen, reason = 0, rxlen = 0;
    bool did = false;

    dcpx_mm_sync(m, l, false);
    if (dcpx_mm_take_abandon(m))
        dcpx_ib_abandon(s);
    if (!l->bound || l->stage != DCPX_LK_LINKED) {
        e->auto_done = false;
        e->x.req_valid = false; /* a request of the guest dies with the link */
        e->mm_logged = m->stage;
        publish_mode(n, e);
        return false;
    }
#ifdef OB_DCPX_AUTOMODE
    if (!e->auto_done) {
        /* one mode machine at a time: both DCPs setting a 5K DSC mode at once crashed the first (HW runs g2an, g2ap); the later session waits for the earlier one's machine */
        for (unsigned j = 0; j < DCPX_NSESS; j++)
            if (j != n && es[j].ss.link.bound && es[j].ss.link.stage == DCPX_LK_LINKED && (!es[j].auto_done || (es[j].mm.stage >= DCPX_MM_HPD && es[j].mm.stage <= DCPX_MM_MODE)) && (j < n || es[j].auto_done)) {
                publish_mode(n, e);
                return false;
            }
        s32 rc = dcpx_mm_start(m, l, 0, 0, 60, 0, now); /* the AUTOMODE flow: the native pick at 60 Hz (w = h = 0; area bound DCPX_NATIVE_MAX_PX) */

        e->auto_done = true; /* once per edge, a failed machine is not restarted until the link has left LINKED and come back */
        e->t_mode_us = 0;
        e->mm_logged = m->stage;
        rl(n, "d=%u mode start rc=%d native@60 ms=%u", n + 1, rc, (u32)((now - e->t_bind_us) / 1000));
    }
#endif
    if (e->x.req_valid && mode_turn(n)) {
        /* W3 A4: the guest's SET_MODE (the HVC only recorded it): the machine starts here, in the tick, with the guest's w x h @ hz; the pick is the
         * machine's (dcpx_pick_mode: no mode is invented) */
        s32 rc = dcpx_mm_start(m, l, e->x.req_w, e->x.req_h, e->x.req_hz, 0, now);

        e->x.req_valid = false;
        e->t_mode_us = 0;
        e->mm_logged = m->stage;
        rl(n, "d=%u guest mode start rc=%d %ux%u@%u ms=%u", n + 1, rc, e->x.req_w, e->x.req_h, e->x.req_hz, (u32)((now - e->t_bind_us) / 1000));
    }
    if (!acted) {
        if (m->posted_op) {
            op = m->posted_op;
            if (dcpx_ib_result(s, &reason, &rxlen) == 0) {
                did = true;
                struct dcpx_mm_in in = {0};
                u64 at = m->post_deadline_us - DCPX_MM_POST_US;

                if (op == DCPZC_OP_GET_HPD)
                    in.rx = dcpx_ib_rx(s, &in.rx_len);
                if (!reason && (op == DCPZC_OP_GET_TIMING || op == DCPZC_OP_GET_COLOR))
                    dcpx_ib_lists(s); /* keep each list the moment its reply is in: the next reply reuses the buffer */
                in.tm = s->z.tm;
                in.tm_len = s->z.tm_len;
                in.cm = s->z.cm;
                in.cm_len = s->z.cm_len;
                rl(n, "d=%u ib %u rc=%d us=%lu ms=%u", n + 1, op, (int)reason, now > at ? now - at : 0, (u32)((now - e->t_bind_us) / 1000));
                if (op == DCPZC_OP_GET_TIMING && !reason) {
                    rl(n, "d=%u timing list entries=%u len=%u", n + 1, dcpx_mode_count(in.tm, in.tm_len), in.tm_len); /* the entries go to the guest (MODES); nothing prints in the tick */
                }
                if (op == DCPZC_OP_GET_COLOR && !reason) {
                    /* W3 colour fix: every colour entry, so the next run shows which one is RGB (words: valid, w1, w2, encoding, 4 x depth, w5) */
                    u32 nc = dcpx_mode_count(in.cm, in.cm_len), k;

                    rl(n, "d=%u color list entries=%u len=%u", n + 1, nc, in.cm_len);
                    for (k = 0; k < nc && k < 24; k++) {
                        const u8 *ce = dcpx_mode_entry(in.cm, in.cm_len, k);
                        u32 cw[6];

                        memcpy(cw, ce, sizeof cw);
                        rl(n, "color[%u] enc=%u depth=%u rgb8=%d raw=%x,%x,%x,%x,%x,%x", k, cw[3], cw[4] / 4, dcpx_color_is_rgb8_sdr(ce), cw[0], cw[1], cw[2], cw[3],
                           cw[4], cw[5]);
                    }
                }
                dcpx_mm_on_result(m, op, (int)reason, now, &in);
            } else {
                dcpx_mm_next(m, now, body, &blen); /* the failure bound of the reply, no post */
                if (dcpx_mm_take_abandon(m))
                    dcpx_ib_abandon(s);
            }
        } else if ((op = dcpx_mm_next(m, now, body, &blen))) {
            u32 rc = (u32)dcpx_ib_post(s, op, body, blen);

            did = true;
            if (rc) {
                rl(n, "d=%u ib %u post failed rc=%u", n + 1, op, rc);
                dcpx_mm_on_result(m, op, (int)rc, now, NULL);
            }
        }
    }
    mode_log(n, e, now);
    publish_mode(n, e);
    return did;
}

#ifdef OB_DCPX_EDID
#define EDID_REPLY_US 2000000ull /* the failure bound of the posted CopyEDID: not a delay, a verdict */
/* OB_DCPX_EDID: ONE CopyEDID per session at the LINKED stage, one retry on the next visit when the reply is not an EDID. The reply is logged raw (rc, length, the first
 * 0x40 data bytes) and run through the pure parser; the blocks are kept in the session (not handed to the guest). Lock held; nothing here waits, allocates or touches MMIO. */
static void edid_done(unsigned n, struct es *e, struct dcpx_sess *s, bool ok)
{
    if (ok || e->ed.tries >= 2) {
        e->ed.st = ok ? 2 : 3;
        if (!ok)
            rl(n, "dcpx: dcpext%u edid given up after %u tries", n, e->ed.tries);
    } else {
        e->ed.st = 0; /* the one retry: posted at the next visit */
    }
    (void)s;
}

static void tick_edid(unsigned n, struct dcpx_sess *s, u64 now)
{
    struct es *e = &es[n];
    const struct dcpx_link *l = &e->ss.link;

    if (e->ed.st >= 2 || !l->bound || l->stage != DCPX_LK_LINKED)
        return;
    if (e->ed.st == 1) {
        const u8 *rx;
        u32 rsn = 0, len = 0;
        int r = dcpx_edid_result(s, &rsn, &rx, &len);

        if (r == 1) {
            if (now - e->ed.t_post_us < EDID_REPLY_US)
                return;
            dcpx_edid_abandon(s);
            rl(n, "dcpx: dcpext%u edid no reply within %lu us", n, (unsigned long)(now - e->ed.t_post_us));
            edid_done(n, e, s, false);
            return;
        }
        if (rsn || !rx) {
            rl(n, "dcpx: dcpext%u edid reply afk rc=0x%x rx_len=%u", n, rsn, len);
            edid_done(n, e, s, false);
        } else {
            struct dcpx_edid_info in;
            u32 k, nb = len < 0x70 + 0x40 ? len : 0x70 + 0x40;
            int st = dcpx_edid_parse(rx, len, s->z.edid, &in);

            rl(n, "dcpx: edid reply d=%u rc=0x%x len=%u rx_len=%u", n, in.rc, in.dlen, len);
            {
                char b[3 * 32 + 1];
                u32 j, m = 0;

                for (j = 0; j < 0x20 && j < len; j++)
                    m += (u32)snprintf(b + m, sizeof b - m, "%02x ", rx[j]);
                rl(n, "dcpx: edid reply d=%u head +00: %s", n, b);
            }
            for (k = 0x70; k < nb; k += 0x20) {
                char b[3 * 32 + 1];
                u32 j, m = 0;

                for (j = k; j < nb && j < k + 0x20; j++)
                    m += (u32)snprintf(b + m, sizeof b - m, "%02x ", rx[j]);
                rl(n, "dcpx: edid reply d=%u data +%02x: %s", n, k - 0x70, b);
            }
            if (st == DCPX_EDID_OK || (st == DCPX_EDID_TRUNC && in.blocks)) {
                s->z.edid_len = in.blocks * 128;
                s->z.edid_ok = st == DCPX_EDID_OK && !in.bad_mask;
                if (in.bad_mask)
                    rl(n, "dcpx: dcpext%u edid blocks=%u sums=bad 0x%x mfg=%04x prod=%04x off=%u%s", n, in.blocks, in.bad_mask, in.mfg, in.prod, in.off,
                       st == DCPX_EDID_TRUNC ? " truncated" : "");
                else
                    rl(n, "dcpx: dcpext%u edid blocks=%u sums=ok mfg=%04x prod=%04x off=%u%s", n, in.blocks, in.mfg, in.prod, in.off, st == DCPX_EDID_TRUNC ? " truncated" : "");
            } else {
                rl(n, "dcpx: dcpext%u edid not found status=%d rc=0x%x len=%u", n, st, in.rc, in.dlen);
            }
            edid_done(n, e, s, st == DCPX_EDID_OK);
        }
        return;
    }
    if (!dcpx_edid_ready(s)) {
        if (!e->ed.nosvc_logged) {
            e->ed.nosvc_logged = true;
            rl(n, "dcpx: dcpext%u edid: linked but no dcpav service announced or opened", n);
        }
        return;
    }
    {
        int rc = dcpx_edid_post(s);

        e->ed.tries++;
        if (rc) {
            rl(n, "dcpx: dcpext%u edid post try %u failed rc=%d", n, e->ed.tries, rc);
            edid_done(n, e, s, false);
            return;
        }
        e->ed.st = 1;
        e->ed.t_post_us = now;
        rl(n, "dcpx: dcpext%u edid post try %u cap 0x%x", n, e->ed.tries, DCPX_EDID_CAP);
    }
}
#endif

/* ---- W3 A4: the flip of an external display (tick side) ---- */

static void view_of(unsigned n, struct dcpx_svc_view *v);

#define XF_JOB_PAGES 64u /* leaves written, or read back, per visit: one chunk of the map job */
#define XF_SWAP_LOG 8u   /* the first swaps of a session get a ring line each (every failure always does) */

/* the map job's ops: the no-wait DART primitives of dcpx.c on this session (ctx), dart 0 = dart-dcpext, 1 = dart-dispext (uncachable leaves) */
static int xo_map(void *ctx, u32 dart, u64 iova, u64 pa, u32 n, bool unc)
{
    (void)unc;
    return dcpx_dart_map_nw(ctx, dart, iova, pa, n);
}

static int xo_unmap(void *ctx, u32 dart, u64 iova, u64 pa, u32 n, bool unc)
{
    (void)unc;
    return dcpx_dart_unmap_nw(ctx, dart, iova, pa, n);
}

static bool xo_flush_post(void *ctx, u32 dart)
{
    return dcpx_dart_flush_post(ctx, dart);
}

static void xo_flush_range(void *ctx, u64 iova, u32 pages)
{
    dcpx_dart_flush_range(ctx, iova, pages);
}

static bool xo_flush_busy(void *ctx, u32 dart)
{
    return dcpx_dart_flush_busy(ctx, dart);
}

static int xo_probe(void *ctx, u32 dart, u64 iova, u64 pa, bool unc)
{
    (void)unc;
    return dcpx_dart_probe(ctx, dart, iova, pa);
}

#ifdef OB_DCPX_LAB_E1
/* OB_DCPX_LAB_E1 (read only): a change of the map / unmap job's stage goes into the timestamp ring (lock held) */
static void e1_job(struct dcpx_sess *s, struct es *e)
{
    const struct dcpx_mapjob *j = &e->x.job;

    if (j->stage != e->e1_jst) {
        e->e1_jst = j->stage;
        dcpx_e1_note(s, 2, j->kind << 8 | j->slot, j->stage);
    }
}
#endif

/* the ring line of a job's end and its effect (lock held) */
static void xf_job_done(unsigned n, struct es *e, u64 now)
{
    struct dcpx_xf *x = &e->x;
    const struct dcpx_mapjob *j = &x->job;
    u32 slot = j->slot, kind = j->kind, why = j->why, fin = dcpx_xf_job_finish(x);

    if (fin == DCPX_XJ_NONE)
        return;
    (void)now;
    if (kind == DCPX_MJ_MAP)
        rl(n, "d=%u map slot=%u pa=0x%lx iova=0x%lx pages=%u visits=%u us=%lu rc=%s%s", n + 1, slot, j->pa, j->iova, j->pages, j->visits, j->t_end_us > j->t_start_us ? j->t_end_us - j->t_start_us : 0,
           dcpx_mapjob_why_name(why), fin == DCPX_XJ_MAP_FAIL && !j->rb_ok ? " rollback incomplete" : "");
    else
        rl(n, "d=%u unmap slot=%u pa=0x%lx iova=0x%lx pages=%u visits=%u us=%lu rc=%s", n + 1, slot, j->pa, j->iova, j->pages, j->visits, j->t_end_us > j->t_start_us ? j->t_end_us - j->t_start_us : 0,
           dcpx_mapjob_why_name(why));
}

#ifdef OB_DCPX_LATCH
#ifdef OB_DCPX_LATCH_DONE
static u32 g_latch_mode = DCPX_LM_DONE;
#else
static u32 g_latch_mode = DCPX_LM_ASK;
#endif

void dcpx_el2_latch_set(u32 mode)
{
    if (mode <= DCPX_LM_DONE)
        __atomic_store_n(&g_latch_mode, mode, __ATOMIC_RELAXED);
}

u32 dcpx_el2_latch_get(void)
{
    return __atomic_load_n(&g_latch_mode, __ATOMIC_RELAXED);
}

/* the question of the latch poll, when nothing else is due on the endpoint (lock held) */
static void xf_latch_ask(struct dcpx_sess *s, struct dcpx_xf *x, u64 now)
{
    int rc;

    if (!dcpx_latch_due(&x->latch, &x->f, now))
        return;
    rc = dcpx_ib_post_wait(s, x->f.swap_id);
    if (rc == 0) {
        dcpx_latch_posted(&x->latch, &x->f, now);
        x->sw_posted = true;
    } else if (rc != DCPX_R_BUSY)
        dcpx_latch_post_failed(&x->latch, &x->f);
}
#endif

/* A swap command of the display's flip core: the post due (x->pend), the reply of the outstanding one, the latch gate, the failure bound. Lock held; the
 * only posts here are the three swap commands (dcpx_ib_post 0xf / 0x12, dcpx_ib_post_layer) and the latch question (xf_latch_ask), one outstanding on the iBoot endpoint. Nothing prints or waits. */
static void xf_swap(unsigned n, struct dcpx_sess *s, struct es *e, u64 now, bool acted)
{
    static const u8 zero12[DCPX_IB_SWAP_END_BODY];
    struct dcpx_xf *x = &e->x;
    struct dcpf *f = &x->f;
#ifdef OB_DCPX_LATCH
    u32 lst = x->latch.st;

    dcpx_latch_arm(&x->latch, f, dcpx_el2_latch_get());
    if (dcpx_latch_lost(&x->latch, f, now)) {
        dcpx_ib_abandon(s);
        x->sw_posted = false;
    }
#endif

    if (x->sw_posted) {
        u32 reason = 0, rxlen = 0;

        if (dcpx_ib_result(s, &reason, &rxlen) == 0) {
            u32 id = 0;
            bool asked = f->wait_posted; /* the reply of the latch question, not of a swap command (always false without OB_DCPX_LATCH) */

            x->sw_posted = false;
#ifdef OB_DCPX_LATCH
            if (asked)
                dcpx_latch_reply(&x->latch, f, reason, now);
#endif
            if (f->step == DCPF_STEP_BEGIN && !reason && rxlen >= 0x18) { /* the swap id of swap_begin: reply bytes + 0x14, as dcp_zc's flip_poll */
                u32 len = 0;
                const u8 *rx = dcpx_ib_rx(s, &len);

                if (rx && len >= 0x18)
                    memcpy(&id, rx + 0x14, 4);
            }
            if (!asked)
                x->pend = dcpf_reply(f, reason, id, now);
        }
    }
#ifdef OB_DCPX_LATCH
    dcpx_latch_poll(&x->latch, f, now); /* as below, or on the DCP's "gone" */
#else
    (void)dcpf_latch_poll(f, now); /* a committed swap is finished (displayed) once its gate ended */
#endif
    if (x->pend != DCPF_ACT_NONE && !x->sw_posted && !acted && f->st != DCPF_ST_DEAD) {
        int rc;

        switch (x->pend) {
            case DCPF_ACT_BEGIN:
                rc = dcpx_ib_post(s, DCPX_IB_SWAP_BEGIN, NULL, 0);
                break;
            case DCPF_ACT_LAYER: {
                const struct dcpf_layer *l = dcpf_act_layer(f);

                rc = dcpx_ib_post_layer(s, l->iova, l->width, l->height, l->stride, l->fmt);
                break;
            }
            default:
                rc = dcpx_ib_post(s, DCPX_IB_SWAP_END, zero12, sizeof zero12);
                break;
        }
        if (rc == 0) {
            dcpx_e1_note(s, 3, (u32)x->pend, f->seq_submitted);
            x->sw_posted = true;
            x->pend = DCPF_ACT_NONE;
        } else if (rc != DCPX_R_BUSY) { /* refused (arguments, transport, crashed): the service of this display stops, nothing more is sent */
            rl(n, "d=%u swap post %u failed rc=%d", n + 1, (u32)x->pend, rc);
            dcpf_fault(f, false);
            x->pend = DCPF_ACT_NONE;
        } /* BUSY: the endpoint has a command pending; the next visit tries again, dcpf_timeout bounds it */
    }
#ifdef OB_DCPX_LATCH
    if (x->pend == DCPF_ACT_NONE && !x->sw_posted && !acted)
        xf_latch_ask(s, x, now);
    if (x->latch.st != lst)
        rl(n, "d=%u latch %s -> %s why=%s asked=%u gone=%u rc=0x%x", n + 1, dcpx_latch_state_name(lst), dcpx_latch_state_name(x->latch.st), dcpx_latch_why_name(x->latch.why), x->latch.asked,
           x->latch.n_gone, x->latch.unknown_rc);
#endif
    if (dcpf_timeout(f, now)) {
        rl(n, "d=%u swap step timeout err=0x%08x seq=%u", n + 1, f->last_err, f->seq_submitted);
        x->pend = DCPF_ACT_NONE;
    }
    /* finished swaps: the core's counters moved */
    if (f->n_ok != x->c_ok || f->n_fail != x->c_fail || f->n_recovered != x->c_rec) {
        u32 lat = f->t_commit > f->t_sub ? (u32)(f->t_commit - f->t_sub) : 0;

        if (f->n_fail != x->c_fail || f->n_recovered != x->c_rec || f->n_ok + f->n_fail + x->t_ok + x->t_fail <= XF_SWAP_LOG)
            rl(n, "d=%u swap seq=%u id=%u rc=%s err=0x%08x us=%u shown=%u want=%u", n + 1, f->seq_done, f->last_id, f->n_fail != x->c_fail ? "fail" : f->n_recovered != x->c_rec ? "recovered" : "ok",
               f->last_err, lat, f->shown, f->want_slot);
        if (f->n_ok != x->c_ok) {
            x->lat_n++;
            x->lat_sum_us += lat;
            if (lat > x->lat_max)
                x->lat_max = lat;
        }
        dcpx_e1_note(s, 4, f->seq_done, f->n_fail != x->c_fail);
        x->c_ok = f->n_ok;
        x->c_fail = f->n_fail;
        x->c_rec = f->n_recovered;
    }
}

#ifdef OB_DCPX_LAB_GOP
/* ---- W3 A5 (LAB ONLY, OB_DCPX_LAB_GOP=1): the internal panel's boot framebuffer as home of display 1 ----
 * Once per SET edge of display 1 (session 0) and only when the SET mode is 1920x1080: EL2 maps the zero-copy GOP (guest RAM that the guest draws into live)
 * as slot 7 through dcpx_svc_map, the same function the guest's MAP reaches: the checks are not bypassed (dcpx_map_check with the hide plan and EL2's ranges,
 * dcpf_map_check, the stage 2 callback, the third map bound of the job). len = ALIGN_UP(stride * 1080, 16 KiB), x5 = the GOP stride (width * 4 of the
 * zero-copy swap, 13824 on the M5 panel, a multiple of 64). When the map is done and the flip core is open, one SHOW of home (dcpx_svc_show 0xff): the DCP
 * scans the top-left 1920x1080 of the GOP. Any refusal logs one line and stops until the next SET edge (no retry, no workaround). The geometry and the stage 2
 * check come from before the guest runs (dcpx_el2_lab_gop_set / _ram); the stage 2 check takes the stage 2 lock briefly, once, as the guest's MAP does. */
#define LAB_BOUND_US 2000000ull /* a failure bound of one phase, not a delay */
static struct {
    bool valid;
    u64 pa;
    u32 w, h, stride;
    bool (*guest_ram)(u64 pa, u64 len);
} g_lab;
static bool map_rule(struct dcpx_map_rule *m);
enum { LAB_IDLE, LAB_MAP, LAB_OPEN, LAB_DONE, LAB_STOP };
static struct {
    u32 stage;
    u64 t0, len;
} g_labs;

void dcpx_el2_lab_gop_set(u64 pa, u32 w, u32 h, u32 stride)
{
    g_lab.pa = pa;
    g_lab.w = w;
    g_lab.h = h;
    g_lab.stride = stride;
    g_lab.valid = pa && w && h;
}

void dcpx_el2_lab_gop_ram(bool (*guest_ram)(u64 pa, u64 len))
{
    g_lab.guest_ram = guest_ram;
}

static void lab_stop(unsigned n, const char *what, s32 rc)
{
    g_labs.stage = LAB_STOP;
    rl(n, "d=%u lab gop %s refused rc=%d", n + 1, what, rc);
}

static void lab_gop(unsigned n, struct es *e, const struct dcpx_svc_view *v, u64 now)
{
    u64 a[5] = {DCPX_HOME_SLOT, g_lab.pa, g_labs.len, g_lab.stride, 0}, out[6];
    struct dcpx_map_rule m;
    s32 rc;

    if (n != 0 || !g_lab.valid)
        return;
    if (!v->modeset) { /* the next SET edge starts again */
        g_labs.stage = LAB_IDLE;
        return;
    }
    switch (g_labs.stage) {
        case LAB_IDLE:
            g_labs.t0 = now;
            if (v->width != 1920 || v->height != 1080 || g_lab.w < 1920 || g_lab.h < 1080 || g_lab.stride < g_lab.w * 4 || (g_lab.stride & 63) || !g_lab.guest_ram) {
                rl(n, "d=%u lab gop geometry refused mode=%ux%u gop=%ux%u stride=%u", n + 1, v->width, v->height, g_lab.w, g_lab.h, g_lab.stride);
                g_labs.stage = LAB_STOP;
                return;
            }
            g_labs.len = ((u64)g_lab.stride * 1080 + DCPF_PAGE - 1) & ~((u64)DCPF_PAGE - 1);
            if (g_labs.len > (u64)g_lab.stride * g_lab.h) { /* never map past the GOP's own rows */
                lab_stop(n, "length", DCPF_E_INVALID);
                return;
            }
            a[2] = g_labs.len;
            if (e->x.slots.admitted[DCPX_HOME_SLOT].len) { /* home was mapped for an earlier edge: it must be this very range */
                if (e->x.slots.admitted[DCPX_HOME_SLOT].pa != g_lab.pa || e->x.slots.admitted[DCPX_HOME_SLOT].len != g_labs.len) {
                    lab_stop(n, "home", DCPF_E_BUSY);
                    return;
                }
                g_labs.stage = LAB_OPEN;
                return;
            }
            g_labs.stage = LAB_MAP;
            /* fall through */
        case LAB_MAP:
            if (!map_rule(&m)) {
                lab_stop(n, "map", DCPF_E_DENIED);
                return;
            }
            rc = dcpx_svc_map(&e->x, v, &m, g_lab.guest_ram, now, a, out);
            if (rc == DCPF_E_BUSY) { /* queued or running: the same call again at the next visit */
                if (now - g_labs.t0 > LAB_BOUND_US) {
                    lab_stop(n, "map timeout", rc);
                    rl(n, "d=%u lab gop map pa=0x%lx len=0x%lx stride=%u rc=%d", n + 1, g_lab.pa, g_labs.len, g_lab.stride, rc);
                }
                return;
            }
            rl(n, "d=%u lab gop map pa=0x%lx len=0x%lx stride=%u rc=%d", n + 1, g_lab.pa, g_labs.len, g_lab.stride, rc);
            if (rc != DCPF_OK) {
                g_labs.stage = LAB_STOP;
                return;
            }
            g_labs.stage = LAB_OPEN;
            g_labs.t0 = now;
            return;
        case LAB_OPEN:
            if (!e->x.open) { /* home mapped, the core opens at a following visit (dcpx_xf_sync) */
                if (now - g_labs.t0 > LAB_BOUND_US)
                    lab_stop(n, "open timeout", DCPF_E_NO_SESSION);
                return;
            }
            a[0] = DCPF_SLOT_GOP;
            rc = dcpx_svc_show(&e->x, v, now, a, out);
            if (rc == DCPF_E_BUSY && now - g_labs.t0 <= LAB_BOUND_US)
                return;
            rl(n, "d=%u lab gop show rc=%d seq=%lu", n + 1, rc, out[0]);
            g_labs.stage = rc == DCPF_OK ? LAB_DONE : LAB_STOP;
            return;
        default:
            return;
    }
}
#endif

/* The display's flip of the session just served (lock held): the effect of a finished job, the core opened or closed to match the mode, one chunk of the
 * job, then the swap commands. One action per visit: nothing is posted or written when tick_link / tick_mode acted. */
static void tick_xflip(unsigned n, struct dcpx_sess *s, u64 now, bool acted)
{
    struct es *e = &es[n];
    struct dcpx_xf *x = &e->x;
    struct dcpx_svc_view v;
    bool abandon;
    int sy;

#ifdef OB_DCPX_LAB_E1
    e1_job(s, e);
#endif
    xf_job_done(n, e, now);
    view_of(n, &v);
    sy = dcpx_xf_sync(x, &v, &abandon);
    if (abandon)
        dcpx_ib_abandon(s); /* a swap command was outstanding when the core closed: drop it from the endpoint */
    if (sy)
        rl(n, "d=%u flip core %s mode=%ux%u@%u gen=%u", n + 1, sy > 0 ? "open" : "closed", v.width, v.height, v.hz, v.mode_gen);
    dcpx_e1_healthy_poll(s, x->open);
#ifdef OB_DCPX_LAB_GOP
    v.flip = x->open ? &x->f : NULL;
    lab_gop(n, e, &v, now);
#endif
    if (dcpx_mapjob_running(&x->job) && !acted) {
        const struct dcpx_mapjob_ops ops = {s, xo_map, xo_unmap, xo_flush_post, xo_flush_busy, xo_probe
                                              , xo_flush_range
        };

        (void)dcpx_mapjob_step(&x->job, now, XF_JOB_PAGES, &ops);
        acted = true;
#ifdef OB_DCPX_LAB_E1
        e1_job(s, e);
#endif
        xf_job_done(n, e, now);
    }
    if (x->open)
        xf_swap(n, s, e, now, acted);
}

/* bit n of hot_mask: the session has work for its next visit (set / cleared under its lock) */
static void hot_update(unsigned n)
{
    const struct es *e = &es[n];
    const struct dcpx_xf *x = &e->x;
    bool hot = dcpx_mapjob_running(&x->job) || x->pend != DCPF_ACT_NONE || x->sw_posted || x->req_valid || (x->open && x->f.st == DCPF_ST_BUSY) ||
               e->mm.posted_op || (e->mm.stage >= DCPX_MM_HPD && e->mm.stage <= DCPX_MM_MODE);

    if (hot)
        __atomic_fetch_or(&hot_mask, 1u << n, __ATOMIC_RELEASE);
    else
        __atomic_fetch_and(&hot_mask, ~(1u << n), __ATOMIC_RELEASE);
}

/* DISPLAY_EV: the state word of PROBE(d) changed since the last visit. DCPX_TICK_EV when this is the 0 -> non-zero edge of the guest-armed mask. */
static u32 ev_note(unsigned n)
{
    struct es *e = &es[n];
    struct dcpx_svc_view v;
    u32 w;

    view_of(n, &v);
    w = dcpx_svc_ev_word(&v);
    if (w == e->ev_word)
        return 0;
    e->ev_word = w;
    return dcpx_dev_note(&dev_mask, DCPX_DISP_OF_SESS(n)) == 0 && __atomic_load_n(&dev_armed, __ATOMIC_ACQUIRE) ? DCPX_TICK_EV : 0;
}

/* After the service of one visit (lock held): a forwarded call the DCP's handler could not defer (dcpx.c answered it itself and counted defer_busy) is
 * taken out of the queue again, once per count. Nothing here prints or waits. */
static void drop_undeferred(struct es *e, const struct dcpx_sess *s)
{
    u32 now = dcpx_info(s)->defer_busy;
    u32 d = now - e->defer_seen;

    e->defer_seen = now;
    for (u32 k = 0; k < d && k < DCPX_FWD_DEPTH; k++)
        if (!dcpx_fwd_drop_tail(&e->ss.fwd))
            break;
}

/* After the link step (lock held): the events of the link for obtb. Returns the port bit to raise, or 0. The event word of the port gets this display's bit. A
 * link that is not a FWD link, and a port without a DP line, say nothing. */
static u32 dp_event(unsigned n, struct es *e)
{
    u32 ev = dcpx_svc_sess_take_events(&e->ss);
    u32 port = e->ss.link.port;

    if (!ev || !e->ss.link.fwd || port < 2 || port > 3 || !(__atomic_load_n(&dp_ports, __ATOMIC_RELAXED) & (1u << port)))
        return 0;
    __atomic_fetch_or(&dp_pend[port], 1u << DCPX_DISP_OF_SESS(n), __ATOMIC_ACQ_REL);
    return 1u << port;
}

#ifdef OB_DCPX_IRQ
static u32 irq_mask;       /* bit n: the line of session n is unmasked at the AIC; set before the unmask, cleared by the take (the read of the event masked it) */
static bool g_irq_on = true;

void dcpx_el2_irq_set(bool on)
{
    __atomic_store_n(&g_irq_on, on, __ATOMIC_RELAXED);
}

bool dcpx_el2_irq_get(void)
{
    return __atomic_load_n(&g_irq_on, __ATOMIC_RELAXED);
}

bool dcpx_el2_irq_armed(void)
{
    return __atomic_load_n(&irq_mask, __ATOMIC_ACQUIRE) != 0;
}

static bool mbox_empty(unsigned n)
{
    const struct dcpx_allow_inst *in = dcpx_allow_inst(n);
    u32 ctl;

    return in && !dpx_rd32(in->asc + ASC_I2A_CTL, &ctl) && (ctl & MB_EMPTY);
}

/* End of a visit, lock held: the line is unmasked again once the mailbox is empty (a message after that read raises the level again). Switched off, after a storm, without a flip core or with a dead
 * session it stays masked from its next event on */
static void irq_rearm(unsigned n)
{
    struct es *e = &es[n];

    e->x.latch.irq = dcpx_el2_irq_get() && !e->irq_storm && e->u5_vec;
    if (!e->x.latch.irq || !e->x.open || e->dead || (__atomic_load_n(&irq_mask, __ATOMIC_ACQUIRE) & (1u << n)) || !mbox_empty(n))
        return;
    __atomic_fetch_or(&irq_mask, 1u << n, __ATOMIC_ACQ_REL);
    aic_unmask_irq(e->u5_vec);
}
#endif

/* one visit of session i, its lock held: up to a few messages, then the work that is due. The ports to raise, as dcpx_el2_tick returns them */
static u32 sess_visit(unsigned i)
{
    struct dcpx_sess *s = dcpx_sess(i);
    u32 ports = 0;
    int r;

    u5_sample(i);
    es[i].ss.now_us = now_us(); /* the port-call handler (and the syslog callback) have no clock of their own */
    r = dcpx_service(s, dcpx_sched_cap(DCPX_SVC_MSGS_PER_VISIT));
    drop_undeferred(&es[i], s);
    if (r < 0 || dcpx_crashed(s)) {
        es[i].dead = true; /* this session only: the others go on */
        if (es[i].x.open)
            dcpf_fault(&es[i].x.f, true); /* the flip core of the display: DEAD, the event set (STATUS tells the guest) */
        __atomic_store_n(&pub_bound[i], 0u, __ATOMIC_RELEASE); /* no tunnel of a dead session counts as bound */
        __atomic_fetch_and(&usable_mask, ~(1u << i), __ATOMIC_RELEASE);
    } else {
        struct es *e = &es[i];

        u64 now;
        bool acted, did;

        now = now_us();
        acted = tick_link(i, s, now);
        did = tick_mode(i, s, now, acted);
        tick_xflip(i, s, now, acted || did);
#ifdef OB_DCPX_EDID
        tick_edid(i, s, now);
#endif
        ports = dp_event(i, e);
        if (dcpx_svc_sess_settle(&e->ss))
            rl(i, "d=%u fwd off after release (deact=%u)", i + 1, e->ss.link.deact_done);
    }
    link_sync(i);
    ports |= ev_note(i);
    hot_update(i);
#ifdef OB_DCPX_IRQ
    irq_rearm(i);
#endif
    return ports;
}

u32 dcpx_el2_tick(void)
{
    u32 mask = __atomic_load_n(&usable_mask, __ATOMIC_ACQUIRE);
    u32 ports;
    u64 t0;
    int i;

    if (!mask)
        return 0;
    if (!spin_trylock(&sched_lock)) { /* another vCPU is choosing: this visit is skipped, counted */
        __atomic_fetch_add(&sched_busy, 1, __ATOMIC_RELAXED);
        return 0;
    }
    i = dcpx_sched_pick(&sched, mask, __atomic_load_n(&hot_mask, __ATOMIC_ACQUIRE), trylock_cb, NULL);
    spin_unlock(&sched_lock);
    if (i < 0)
        return 0;
    t0 = get_ticks();
    ports = sess_visit((unsigned)i);
    spin_unlock(&es[i].lock);
    if (spin_trylock(&sched_lock)) {
        dcpx_sched_done(&sched, NS(get_ticks() - t0));
        spin_unlock(&sched_lock);
    }
    return ports;
}

#ifdef OB_DCPX_IRQ
bool dcpx_el2_irq_event(u32 event, u32 *ports)
{
    u32 vec = aic ? dcpf_aic_event_vector(event, aic->max_irq) : ~0u;
    unsigned n;
    struct es *e;

    *ports = 0;
    for (n = 0; n < DCPX_NSESS; n++)
        if (es[n].u5_vec && es[n].u5_vec == vec)
            break;
    if (n == DCPX_NSESS)
        return false;
    e = &es[n];
    __atomic_fetch_and(&irq_mask, ~(1u << n), __ATOMIC_ACQ_REL); /* the read of the event masked the line */
    __atomic_fetch_add(&e->irq_takes, 1, __ATOMIC_RELAXED);
    if (!spin_trylock(&e->lock)) {
        __atomic_fetch_add(&e->irq_parked, 1, __ATOMIC_RELAXED);
        return true; /* masked until the next visit, a tick's at the latest */
    }
    if (dcpf_storm_take(&e->storm, now_us()) && !e->irq_storm) {
        e->irq_storm = true; /* the line stays masked until the next boot, the ticks go on */
        rl(n, "d=%u mailbox interrupt off: more than %u in %u us", n + 1, DCPF_IRQ_STORM_MAX, DCPF_IRQ_STORM_WINDOW_US);
    }
    for (u32 k = 0; k < 4 && !e->dead && (k == 0 || !mbox_empty(n)); k++)
        *ports |= sess_visit(n);
    spin_unlock(&e->lock);
    return true;
}

u32 dcpx_el2_kick(unsigned n)
{
    u32 ports = 0;

    if (n >= DCPX_NSESS || !dcpx_el2_irq_get() || !(__atomic_load_n(&usable_mask, __ATOMIC_ACQUIRE) & (1u << n)) || !spin_trylock(&es[n].lock))
        return 0; /* the ticks do it */
    if (!es[n].dead) {
        es[n].kicks++;
        ports = sess_visit(n);
    }
    spin_unlock(&es[n].lock);
    return ports;
}
#endif

void dcpx_el2_set_dp_ports(u32 mask)
{
    __atomic_store_n(&dp_ports, mask & (BIT(2) | BIT(3)), __ATOMIC_RELEASE);
}

void dcpx_el2_dp_clear(void)
{
    for (unsigned p = 2; p <= 3; p++)
        __atomic_store_n(&dp_pend[p], 0, __ATOMIC_RELEASE);
}

void dcpx_el2_note_raised(unsigned port)
{
    if (port >= 2 && port <= 3)
        __atomic_fetch_add(&dp_raised[port], 1, __ATOMIC_RELAXED);
}

s32 dcpx_el2_dpev_ack(unsigned port, u64 out[6])
{
    u32 m, q = 0;

    memset(out, 0, 6 * sizeof out[0]);
    if (port < 2 || port > 3 || !(__atomic_load_n(&dp_ports, __ATOMIC_ACQUIRE) & (1u << port)))
        return DCPF_E_INVALID;
    m = __atomic_exchange_n(&dp_pend[port], 0, __ATOMIC_ACQ_REL);
    for (unsigned d = 1; d <= DCPX_NSESS; d++)
        if (m & (1u << d))
            q += __atomic_load_n(&es[DCPX_SESS_OF_DISP(d)].ss.fwd.n, __ATOMIC_RELAXED); /* informational, read without the session lock */
    __atomic_fetch_add(&dp_acked[port], 1, __ATOMIC_RELAXED);
    out[0] = m;
    out[1] = q;
    return DCPF_OK;
}

/* ---- the guest's call ---- */

/* A dead session is taken up again at a plug event only: the guest's DPX_TUNNEL, down (the cable went: the DCP can then be told to let the display go, as at
 * any unplug) or up. One try per event, DCPX_REVIVE_PAUSE_US between two, nothing for a DCP that crashed. Lock held; one pass over the ring pointers, no wait. */
#define DCPX_REVIVE_PAUSE_US 1000000ull
static void plug_revive(unsigned n, u64 now)
{
    struct es *e = &es[n];
    struct dcpx_sess *s = dcpx_sess(n);
    int rc;

    if (!e->dead || !dcpx_revivable(s) || (e->t_revive_us && now - e->t_revive_us < DCPX_REVIVE_PAUSE_US))
        return;
    e->t_revive_us = now;
    rc = dcpx_revive(s);
    rl(n, "d=%u dead session at a plug event: revive rc=%d", n + 1, rc);
    if (rc)
        return;
    e->dead = false;
    __atomic_fetch_or(&usable_mask, 1u << n, __ATOMIC_RELEASE);
}

static void view_of(unsigned n, struct dcpx_svc_view *v)
{
    struct dcpx_sess *s = dcpx_sess(n);
    const struct dcpx_info *inf = dcpx_info(s);
    const struct es *e = &es[n];

    memset(v, 0, sizeof *v);
    v->present = e->gate_run && e->gate == DCPX_GATE_OK;
    v->attaching = e->attaching;
    v->dead = e->dead || dcpx_crashed(s);
    v->attach_rc = inf->attach_rc;
    v->step = (u8)(inf->attach_rc < 0 ? -inf->attach_rc : inf->attach_rc == 0 ? DCPX_STEP_OPEN : 0);
    v->msgs = inf->msgs;
    v->syslog_lines = inf->syslog_lines;
    v->cnt = e->ss.cnt; /* counters, read without the session lock */
    /* W3 A1: the link and the mode machine, as published (the tick writes them under the session lock; word-sized reads here) */
    {
        u64 pm = __atomic_load_n(&pub_mode[n], __ATOMIC_ACQUIRE);
        u32 ls = __atomic_load_n(&e->ss.link.stage, __ATOMIC_RELAXED);
        bool bound = __atomic_load_n(&e->ss.link.bound, __ATOMIC_RELAXED);

        v->linked = bound && ls == DCPX_LK_LINKED;
        v->mm_stage = (u32)(pm >> 48);
        v->modeset = v->linked && v->mm_stage == DCPX_MM_SET;
        if (v->modeset) {
            v->width = (u32)(pm & 0xffff);
            v->height = (u32)((pm >> 16) & 0xffff);
            v->hz = (u32)((pm >> 32) & 0xffff);
        }
        v->mm_why = __atomic_load_n(&e->mm.why, __ATOMIC_RELAXED);
        v->mm_rc = __atomic_load_n(&e->mm.rc, __ATOMIC_RELAXED);
        v->mm_picked = __atomic_load_n(&e->mm.picked, __ATOMIC_RELAXED);
        v->mode_gen = __atomic_load_n(&pub_gen[n], __ATOMIC_RELAXED);
        v->n_timings = dcpx_mode_count(s->z.tm, s->z.tm_len);
        v->n_colors = dcpx_mode_count(s->z.cm, s->z.cm_len);
        v->tm = s->z.tm;
        v->tm_len = s->z.tm_len;
#ifdef OB_DCPX_EDID
        v->edid = s->z.edid;
        v->edid_len = s->z.edid_len;
        v->edid_ok = s->z.edid_ok;
#endif
        /* W3 A4: PROBE bits 5 / 6 and the claim on the iBoot endpoint (v->flip is set by the callers that hold the session lock) */
        v->flip_ok = !v->dead && (inf->slot_win & DCPX_SLOT_WIN_OK) == DCPX_SLOT_WIN_OK;
        v->home = e->x.slots.home;
        v->req_pending = e->x.req_valid;
        v->swap_busy = e->x.req_valid || e->x.pend != DCPF_ACT_NONE || e->x.sw_posted || (e->x.open && e->x.f.st == DCPF_ST_BUSY);
    }
}

static bool tun_up_fwd(const struct dcpx_req *r, u64 x2)
{
    return r->op == DCPX_OP_DPX_TUNNEL && ((x2 >> DCPX_TUN_DIR_SHIFT) & 0xff) == 1 && ((x2 >> DCPX_TUN_FLAGS_SHIFT) & 0xff & DCPX_TUN_FLAG_FWD);
}

/* FWD is accepted only on a port that has the DP line (the record's DP_EV): without it nothing would tell obtb a call is queued */
static bool port_has_dp_line(u64 x2)
{
    u32 port = (u32)(x2 >> DCPX_TUN_PORT_SHIFT) & 0xff;

    return port >= 2 && port <= 3 && (__atomic_load_n(&dp_ports, __ATOMIC_ACQUIRE) & (1u << port));
}

static void note_bind(unsigned n, u64 x3)
{
    struct es *e = &es[n];
    const struct dcpx_link *l = &e->ss.link;

    rl(n, "d=%u bind port=%u dpin=%u word=0x%lx cookie=0x%lx", n + 1, l->port, l->k, l->word, x3);
    e->logged_stage = l->stage;
    e->t_bind_us = now_us();
    e->t_link_us = 0;
    e->t_mode_us = 0;
    e->t_rate0_us = 0;
    e->auto_done = false;
}

/* the MAP rule of this launch: the guest's window and EL2's own ranges as dcpx_el2_hide_prepare was given them, and the hide plan; false when there is none
 * (a MAP is then refused: dcpx_map_check without a plan would skip the hidden-range test) */
static bool map_rule(struct dcpx_map_rule *m)
{
    const struct dcpx_hide_plan *p = dcpx_el2_hide_get();

    if (!g_rule_ok || !p)
        return false;
    *m = (struct dcpx_map_rule){.win_base = g_gwin.pa, .win_len = g_gwin.len, .hide = p, .el2 = g_el2r, .nel2 = g_el2r_n};
    return true;
}

/* MAP / UNMAP / SHOW / STATUS / GATE of a display (the flip state is under the session lock: try-lock, DCPF_E_BUSY counted when it is held). No MMIO, print
 * or wait here: a MAP only checks and queues its job (the tick writes the leaves), a SHOW only submits to the flip core (a visit posts: the tick, or dcpx_el2_kick right behind the call). guest_ram is the
 * stage 2 check of el2_guest.c (it takes the stage 2 lock briefly, as display 0's MAP does). */
static s32 xf_hvc(unsigned n, const struct dcpx_req *r, const u64 a[5], bool (*guest_ram)(u64 pa, u64 len), u64 out[6])
{
    struct es *e = &es[n];
    struct dcpx_svc_view v;
    struct dcpx_map_rule m;
    s32 rc;
    u64 now;

    if (!spin_trylock(&e->lock)) {
        __atomic_fetch_add(&g_dpx_busy, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&e->x_busy, 1, __ATOMIC_RELAXED);
        memset(out, 0, 6 * sizeof out[0]);
        return DCPF_E_BUSY;
    }
    view_of(n, &v);
    v.flip = e->x.open ? &e->x.f : NULL;
    now = now_us();
    switch (r->op) {
        case DCPF_OP_MAP:
            if (!map_rule(&m)) {
                memset(out, 0, 6 * sizeof out[0]);
                rc = DCPF_E_DENIED;
            } else
                rc = dcpx_svc_map(&e->x, &v, &m, guest_ram, now, a, out);
            break;
        case DCPF_OP_UNMAP:
#ifdef OB_DCPX_LAB_NOUNMAP /* LAB ONLY: answer OK, touch neither the DART nor the slot (the slot stays mapped) */
            if (!v.dead && a[0] < DCPF_SLOTS) {
                memset(out, 0, 6 * sizeof out[0]);
                rc = DCPF_OK;
            } else
#endif
            rc = dcpx_svc_unmap(&e->x, &v, !e->ss.link.bound || e->ss.link.stage == DCPX_LK_IDLE, now, a, out);
            rl(n, "d=%u unmap req slot=%lu -> rc=%d shown=%u want=%u st=%u latching=%d prev=%u", n + 1, (unsigned long)a[0], (int)rc, e->x.f.shown, e->x.f.want_slot, (u32)e->x.f.st, (int)e->x.f.latching, e->x.f.prev_shown);
            break;
        case DCPF_OP_SWAP:
            rc = dcpx_svc_show(&e->x, &v, now, a, out);
            break;
        case DCPF_OP_GATE:
            rc = dcpx_svc_gate(&e->x, &v, a, out);
            break;
        default: /* STATUS: clears the events it names, so it takes the lock as soon as a flip core exists */
            rc = dcpx_svc_status(&v, a[0], out);
            break;
    }
    hot_update(n);
    spin_unlock(&e->lock);
    return rc;
}

s32 dcpx_el2_ext(const struct dcpx_req *r, const u64 a[5], bool (*guest_ram)(u64 pa, u64 len), u64 out[6])
{
    struct dcpx_svc_view v;
    unsigned n = r->sess;
    struct es *e;
    u64 x2 = a[0], x3 = a[1];
    bool was;
    s32 rc;
    u64 now;

    if (n >= DCPX_NSESS) {
        memset(out, 0, 6 * sizeof out[0]);
        return DCPF_E_INVALID;
    }
    e = &es[n];
    if (r->op == DCPF_OP_MAP || r->op == DCPF_OP_UNMAP || r->op == DCPF_OP_SWAP || r->op == DCPF_OP_STATUS || r->op == DCPF_OP_GATE)
        return xf_hvc(n, r, a, guest_ram, out);
    if (r->op <= DCPF_OP_TIMES) { /* PROBE, IRQ, TIMES: reads only, no lock */
        view_of(n, &v);
        return dcpx_svc_ext2(r, &v, &e->ss, x2, x3, 0, out);
    }
    if (!spin_trylock(&e->lock)) {
        __atomic_fetch_add(&g_dpx_busy, 1, __ATOMIC_RELAXED);
        memset(out, 0, 6 * sizeof out[0]);
        return DCPF_E_BUSY;
    }
    now = now_us();
    if (r->op == DCPX_OP_DPX_TUNNEL)
        plug_revive(n, now);
    view_of(n, &v); /* under the lock: the kept lists of MODES do not change while it is read */
    e->ss.now_us = now;
    was = e->ss.link.bound;
    if (tun_up_fwd(r, x2) && !port_has_dp_line(x2)) {
        rl(n, "d=%u fwd needs the DP line port=%u", n + 1, (u32)(x2 >> DCPX_TUN_PORT_SHIFT) & 0xff);
        memset(out, 0, 6 * sizeof out[0]);
        rc = DCPF_E_INVALID;
    } else {
        struct dcpx_fwd_ent head;

        /* a REPLY: the head's push time goes with the answer the call hands back (fwd_answer), for the finish time and the ring line */
        e->pend_timed = r->op == DCPX_OP_DPX_REPLY && dcpx_fwd_get(&e->ss.fwd, &head);
        e->pend_t_us = e->pend_timed ? head.t_us : 0;
        rc = dcpx_svc_ext2(r, &v, &e->ss, x2, x3, now, out);
        if (rc == DCPF_OK && r->op == DCPX_OP_SET_MODE && out[0] == 1) {
            /* W3 A4: the decision is "start": record it. The machine starts in the tick (tick_mode), never here (check_ob_dcpx pins the call sites). The
             * session lock is held and view_of ran under it, so the decision and the record are one step. */
            u64 w = x2 & 0xffff, h = (x2 >> 16) & 0xffff, hz = (x2 >> 32) & 0xffff;

            dcpx_xf_request_mode(&e->x, (u32)w, (u32)h, (u32)hz);
            hot_update(n);
        }
        if (e->pend_timed && rc == DCPF_OK && head.id == DCPX_PC_SET_RATE && (head.value & 0xff) == 0 && e->fin.rc == 0)
            e->t_rate0_us = now; /* the DCP was answered SetLinkRate 0 rc 0: the link was taken down (the gate's t_rate0_ms) */
        if (e->pend_timed && rc == DCPF_OK)
            rl(n, "d=%u fwd %s q_us=%lu rc=%u value=0x%lx", n + 1, dcpx_call_name(head.id), e->ss.fwd.rt_last_us, e->fin.rc, e->fin.val);
        e->pend_timed = false;
        if (rc == DCPF_OK && r->op == DCPX_OP_DPX_TUNNEL) {
            if (((x2 >> DCPX_TUN_DIR_SHIFT) & 0xff) == 1)
                note_bind(n, x3);
            else if (was)
                rl(n, "d=%u unbind", n + 1);
        }
    }
    link_sync(n);
    spin_unlock(&e->lock);
    return rc;
}

s32 dcpx_el2_svc(const struct dcpx_req *r, u64 x2, u64 x3, u64 out[6])
{
    struct dcpx_svc_view v[DCPX_NSESS];
    struct dcpx_svc_sess *ss[DCPX_NSESS];
    unsigned held = 0;
    s32 rc;
    u64 now;

    if (r->op == DCPX_OP_DISPLAY_EV) /* lock-free: an atomic mask and the arm flag */
        return dcpx_svc_display_ev(&dev_mask, &dev_armed, x2, out);
    for (unsigned i = 0; i < DCPX_NSESS; i++) {
        if (!spin_trylock(&es[i].lock)) {
            while (held)
                spin_unlock(&es[--held].lock);
            __atomic_fetch_add(&g_dpx_busy, 1, __ATOMIC_RELAXED);
            memset(out, 0, 6 * sizeof out[0]);
            return DCPF_E_BUSY;
        }
        held++;
    }
    now = now_us();
    for (unsigned i = 0; i < DCPX_NSESS; i++) {
        if (r->op == DCPX_OP_DPX_TUNNEL && !es[i].ss.link.bound)
            plug_revive(i, now);
        view_of(i, &v[i]);
        ss[i] = &es[i].ss;
    }
    if (tun_up_fwd(r, x2) && !port_has_dp_line(x2)) {
        rl(0, "d=0 fwd needs the DP line port=%u", (u32)(x2 >> DCPX_TUN_PORT_SHIFT) & 0xff);
        memset(out, 0, 6 * sizeof out[0]);
        rc = DCPF_E_INVALID;
    } else {
        rc = dcpx_svc_svc(r, v, ss, x2, x3, now, out);
        if (rc == DCPF_OK && out[0] >= 1 && out[0] <= DCPX_NSESS) {
            note_bind(DCPX_SESS_OF_DISP(out[0]), x3);
            link_sync(DCPX_SESS_OF_DISP(out[0]));
        }
    }
    while (held)
        spin_unlock(&es[--held].lock);
    return rc;
}

/* ---- the monitor ---- */

/* the byte offset of the window of the crashlog buffer that the next status snapshot copies (monitor: dcpx crash <offset>) */
static volatile u32 g_cr_off;

void dcpx_el2_crashlog_at(u32 off)
{
    g_cr_off = off;
}

void dcpx_el2_stat(unsigned n, struct dcpx_el2_stat *st)
{
    struct dcpx_svc_view v;
    struct dcpx_sess *s = dcpx_sess(n);
    const struct dcpx_info *inf;
    const struct dcpx_txq *q;
    const struct es *e = &es[n];

    memset(st, 0, sizeof *st);
    if (!s)
        return;
    inf = dcpx_info(s);
    q = dcpx_txq(s);
    view_of(n, &v);
    st->state = dcpx_svc_state(&v);
    st->gate = e->gate_run ? e->gate : -1;
    st->attach_rc = inf->attach_rc;
    st->attach_ms = e->attach_ms;
    st->step = v.step;
    st->dead = v.dead;
    st->crashed = dcpx_crashed(s);
    st->msgs = inf->msgs;
    st->syslog_lines = inf->syslog_lines;
    st->cnt = e->ss.cnt;
    st->link = e->ss.link;
    st->fwd_q = e->ss.fwd.n;
    st->fwd_replied = e->ss.fwd.replied;
    st->fwd_timeout = e->ss.fwd.timeout;
    st->fwd_stale = e->ss.fwd.stale;
    st->fwd_on = e->ss.fwd.on;
    st->fwd_dropped = e->ss.fwd.dropped;
    st->rt_last_us = e->ss.fwd.rt_last_us;
    st->rt_max_us = e->ss.fwd.rt_max_us;
    st->fin_last_us = e->fin_last_us;
    st->fin_max_us = e->fin_max_us;
    st->ls = e->ss.ls;
    st->defer_busy = inf->defer_busy;
    st->txq_deferred = q->deferred;
    st->txq_late = q->late;
    st->txq_refused = q->refused;
    st->txq_pending = q->n;
    st->txq_merged = q->merged;
    st->txq_stalls = q->stalls;
    st->rx_held = inf->rx_held;
    st->unanswered = inf->unanswered;
    st->revived = inf->revived;
    st->ring_total = dcpx_lring(s)->total;
    st->u5_vec = e->u5_vec;
    st->u5_samples = e->u5_samples;
    st->u5_hi_with_msg = e->u5_hi_msg;
    st->u5_lo_with_msg = e->u5_lo_msg;
    st->u5_hi_empty = e->u5_hi_empty;
    st->pool = dcpx_pool_given(s);
    st->mm = e->mm;
    st->n_timings = dcpx_mode_count(s->z.tm, s->z.tm_len);
    st->tm = s->z.tm;
    st->tm_len = s->z.tm_len;
    st->crashlog_len = 0;
    st->crashlog_buflen = s->z.cr_len;
    st->crashed_seen = s->z.crashed;
    if (s->z.crashed && s->z.cr_len) {
        u32 cn = s->z.cr_len < sizeof st->crashlog ? (u32)s->z.cr_len : (u32)sizeof st->crashlog;

        if (s->z.cr_pa) {
            if (g_cr_off < s->z.cr_len) {
                cn = s->z.cr_len - g_cr_off < cn ? (u32)(s->z.cr_len - g_cr_off) : cn;
                dc_civac_range((void *)((s->z.cr_pa + g_cr_off) & ~63ull), (cn + 127) & ~63u);
                memcpy(st->crashlog, (const void *)(s->z.cr_pa + g_cr_off), cn);
                st->crashlog_len = cn;
            }
        } else if (s->z.cr_dva && dcpx_crashlog_read(s, st->crashlog, cn, g_cr_off)) { /* the buffer the DCP named in its crash word: through its DART, under the same stage-1 read check as every other DCP buffer (s1_ok); nothing is mapped or widened */
            st->crashlog_len = cn;
        }
    }
    st->crashlog_pa = s->z.cr_dva; /* IOVA the DCP named */
    st->n_colors = dcpx_mode_count(s->z.cm, s->z.cm_len);
    st->t_link_ms = ms_since_bind(e, e->t_link_us);
    st->t_mode_ms = ms_since_bind(e, e->t_mode_us);
    st->t_rate0_ms = ms_since_bind(e, e->t_rate0_us);
    /* W3 A4: the display's flip, read without the lock (counters; a torn word at worst) */
    st->slot_win = inf->slot_win;
    st->xf_open = e->x.open;
    st->xf_home = e->x.slots.home;
    st->xf_maps = e->x.n_maps;
    st->xf_unmaps = e->x.n_unmaps;
    st->xf_job_fail = e->x.n_job_fail;
    st->xf_ok = e->x.t_ok + (e->x.open ? e->x.f.n_ok : 0);
    st->xf_fail = e->x.t_fail + (e->x.open ? e->x.f.n_fail : 0);
    st->xf_recov = e->x.t_rec + (e->x.open ? e->x.f.n_recovered : 0);
    st->xf_busy = __atomic_load_n(&e->x_busy, __ATOMIC_RELAXED);
    st->xf_lat_max_us = e->x.lat_max;
    st->latch = e->x.latch;
    st->irq_takes = e->irq_takes;
    st->irq_parked = e->irq_parked;
    st->kicks = e->kicks;
    st->irq_storm = e->irq_storm;
#ifdef OB_DCPX_IRQ
    st->irq_armed = (__atomic_load_n(&irq_mask, __ATOMIC_RELAXED) >> n) & 1u;
#endif
    st->xf_id = e->x.f.last_id;
    st->xf_id_gaps = e->x.f.id_gaps;
    st->xf_held_end = e->x.f.n_held_end;
    st->xf_lat_avg_us = e->x.lat_n ? (u32)(e->x.lat_sum_us / e->x.lat_n) : 0;
}

void dcpx_el2_glob(struct dcpx_el2_glob *g)
{
    memset(g, 0, sizeof *g);
    g->sched = sched; /* a copy, read without the lock */
    g->sched_busy = __atomic_load_n(&sched_busy, __ATOMIC_RELAXED);
    g->dpx_busy = __atomic_load_n(&g_dpx_busy, __ATOMIC_RELAXED);
    g->refused = __atomic_load_n(&g_refused, __ATOMIC_RELAXED);
    g->refused_pa = __atomic_load_n(&g_refused_pa, __ATOMIC_RELAXED);
    g->flip_hold_ns = dcp_flip_lock_hold_max_ns();
    for (unsigned p = 2; p <= 3; p++) {
        g->dpev_raised[p - 2] = __atomic_load_n(&dp_raised[p], __ATOMIC_RELAXED);
        g->dpev_acked[p - 2] = __atomic_load_n(&dp_acked[p], __ATOMIC_RELAXED);
    }
}

const char *dcpx_el2_ring_line(unsigned n, u32 i)
{
    struct dcpx_sess *s = dcpx_sess(n);

    return s ? dcpx_lring_get(dcpx_lring(s), i) : NULL;
}

/* ---- the hide plan ---- */

#define HIDE_GMMIO_MAX 32
/* observed 206 region-id-* entries (16 bytes each) in /chosen/carveout-memory-map in the 2026-12-05 capture; cap 512 is 2x that, rounded up (static, 8 KiB) */
#define HIDE_RESV_MAX  512
#define PG4K           0x1000ull

static struct dcpx_hide_sess g_hs[DCPX_NSESS];
static struct dcpx_range g_gmmio[HIDE_GMMIO_MAX], g_resv[HIDE_RESV_MAX];
static char g_gmmio_name[HIDE_GMMIO_MAX][32]; /* the /arm-io node of each g_gmmio entry, for the refusal line */

u32 dcpx_el2_latched_mask(void)
{
    u32 m = 0;

    for (unsigned i = 0; i < DCPX_NSESS; i++)
        if (dcpx_sess(i)->z.latched)
            m |= 1u << i;
    return m;
}

const struct dcpx_hide_plan *dcpx_el2_hide_get(void)
{
    return g_plan_ok ? &g_plan : NULL;
}

static bool guest_ram_cb(void *ctx, u64 pa, u64 len)
{
    (void)ctx;
    return len && (el2_s2_in_dram(pa) || el2_s2_in_dram(pa + len - 1));
}

static int adt_reg0_range(const char *path, struct dcpx_range *r)
{
    int pathv[8];
    u64 base, size;

    if (adt_path_offset_trace(adt, path, pathv) < 0 || adt_get_reg(adt, pathv, "reg", 0, &base, &size) < 0 || !size)
        return -1;
    r->pa = base & ~(PG4K - 1);
    r->len = ((base + size + PG4K - 1) & ~(PG4K - 1)) - r->pa;
    return 0;
}

/* every enabled SID of one DART (the enable word is a bit per SID) with its L0 from the TTBR word; an SID whose TTBR the allow table does not list
 * or whose valid bit is clear gets l0 0 and so makes the session incomplete (nothing is walked blind) */
static void fill_dart(u64 base, struct dcpx_hide_dart *d, const char *what, unsigned n, bool verbose)
{
    u32 en;

    memset(d, 0, sizeof *d);
    if (dpx_rd32(base + 0xc00, &en))
        return;
    for (u32 sid = 0; sid < 32; sid++) {
        u32 ttbr = 0;
        u64 l0 = 0;

        if (!(en & BIT(sid)))
            continue;
        if (d->nsid >= DCPX_HIDE_MAX_SID) {
            d->nsid = 0; /* more SIDs than the plan holds: incomplete */
            return;
        }
        if (!dpx_rd32(base + 0x1400 + 4 * sid, &ttbr) && (ttbr & 1))
            l0 = (u64)((ttbr >> 2) & 0xfffffff) << 14;
        if (verbose)
            printf("dcpx: hide dcpext%u %s sid %u ttbr 0x%08x l0 0x%lx%s\n", n, what, sid, ttbr, l0, l0 ? "" : " (not walkable)");
        d->sid[d->nsid++] = (struct dcpx_hide_sid){sid, l0};
    }
}

/* The display pipe node dispext<N> (N = 0..DCPX_NSESS-1, exact name) is the session's own: its reg[0] is a 64 MiB aperture (ADT capture: dispext0 reg[0]
 * 0x2b0000000 size 0x4000000, dispext1 0x390000000, dispext2 0x300000000, dispext3 0x304000000) that contains the session's own dcpext<N>, dart-dcpext<N>
 * and dart-dispext<N> blocks, and reg[3] (8 MiB) covers dcpext<N>. The dcpext<N> firmware drives that pipe and Windows has no driver for it, so it is not a
 * guest-owned sharer. admac-dispext*, dart-dispext*-isoc and every other prefix are not matched by this rule. */
static bool is_own_pipe(const char *name)
{
    return name && !strncmp(name, "dispext", 7) && name[7] >= '0' && name[7] < (char)('0' + DCPX_NSESS) && !name[8];
}

static bool is_ours(const char *name)
{
    return name && (is_own_pipe(name) || !strncmp(name, "dcpext", 6) || !strncmp(name, "dart-dcpext", 11) || !strncmp(name, "dart-dispext", 12));
}

/* the register pages of /arm-io children that are not ours and share a page with one of the latched sessions' pages: the guest owns those */
static int collect_guest_mmio(u32 *n)
{
    int io_path[8] = {0}, path[8] = {0}, depth = 0, node;

    *n = 0;
    if (adt_path_offset_trace(adt, "/arm-io", io_path) < 0)
        return -1;
    while (io_path[depth] && depth < 6) {
        path[depth] = io_path[depth];
        depth++;
    }
    node = path[depth - 1];
    ADT_FOREACH_CHILD(adt, node)
    {
        u64 b, sz;

        const char *nm = adt_get_name(adt, node);

        if (is_ours(nm))
            continue;
        path[depth] = node;
        path[depth + 1] = 0;
        for (int k = 0; adt_get_reg(adt, path, "reg", k, &b, &sz) == 0; k++) {
            u64 lo = b & ~(PG4K - 1), hi = (b + sz + PG4K - 1) & ~(PG4K - 1);

            if (!sz)
                continue;
            for (unsigned i = 0; i < DCPX_NSESS; i++) {
                if (!g_hs[i].latched)
                    continue;
                for (u32 m = 0; m < g_hs[i].nmmio; m++)
                    if (lo < g_hs[i].mmio[m].pa + g_hs[i].mmio[m].len && g_hs[i].mmio[m].pa < hi) {
                        if (*n < HIDE_GMMIO_MAX) {
                            g_gmmio[*n] = (struct dcpx_range){lo, hi - lo};
                            snprintf(g_gmmio_name[*n], sizeof g_gmmio_name[*n], "%s", nm ? nm : "?");
                        }
                        (*n)++; /* keep counting past the cap: the caller refuses and prints the real count */
                        goto next_reg;
                    }
            }
        next_reg:;
        }
    }
    return *n > HIDE_GMMIO_MAX ? -1 : 0;
}

static bool overlaps(const struct dcpx_range *r, u32 n, u64 pa, u64 len)
{
    for (u32 i = 0; i < n; i++)
        if (r[i].pa < pa + len && pa < r[i].pa + r[i].len)
            return true;
    return false;
}

/* iBoot's carveout map: a leaf into one is not guest RAM (the guest is given none of it); one that overlaps a forbidden range is not trusted as such */
static int collect_reserved(const struct dcpx_range *forbid, u32 nforbid, u32 *n)
{
    int node = adt_path_offset(adt, "/chosen/carveout-memory-map");

    *n = 0;
    if (node < 0)
        return 0;
    ADT_FOREACH_PROPERTY(adt, node, prop)
    {
        u64 b, s;

        if (strncmp(prop->name, "region-id-", 10) || (prop->size & 0x7fffffffu) != 16)
            continue;
        memcpy(&b, prop->value, 8);
        memcpy(&s, prop->value + 8, 8);
        if (!s || b + s < b || overlaps(forbid, nforbid, b, s))
            continue;
        if (*n < HIDE_RESV_MAX)
            g_resv[*n] = (struct dcpx_range){b, s};
        (*n)++; /* keep counting past the cap: the caller refuses and prints the real count */
    }
    return *n > HIDE_RESV_MAX ? -1 : 0;
}

static const char *why_name(u32 why)
{
    static const char *const n[] = {"ok", "bad range", "forbidden range", "register page shared", "pool overlap", "incomplete", "table read",
                                    "bad table entry", "table alias", "too many", "leaf into guest RAM"};

    return why < sizeof n / sizeof n[0] ? n[why] : "?";
}

int dcpx_el2_hide_prepare(const struct dcpx_range *forbid, u32 nforbid, bool verbose)
{
    return hide_build(forbid, nforbid, verbose, dcpx_el2_latched_mask());
}

/* the plan for the sessions of `latched`: the ones that latched (the launch), or the ones about to (the trial of dcpx_el2_attach_all) */
static int hide_build(const struct dcpx_range *forbid, u32 nforbid, bool verbose, u32 latched)
{
    struct dcpx_hide_env env = {.rd64 = dram_rd64, .guest_ram = guest_ram_cb, .forbid = forbid, .nforbid = nforbid, .guest_mmio = g_gmmio,
                                .reserved = g_resv};
    u32 nres = 0, ngm = 0, pools = 0, ndram = 0, nmmio = 0;
    int rc;

    g_plan_ok = false;
    /* the MAP rule's inputs (W3 A4): forbid[0] is the guest's window, the rest EL2's own ranges (uefi_launch.c dcpx_launch_hide) */
    g_rule_ok = false;
    if (nforbid >= 1 && nforbid - 1 <= EL2R_MAX) {
        g_gwin = forbid[0];
        memcpy(g_el2r, forbid + 1, (nforbid - 1) * sizeof g_el2r[0]);
        g_el2r_n = nforbid - 1;
        g_rule_ok = true;
    }
    memset(g_hs, 0, sizeof g_hs);
    g_guarded = true;
    for (unsigned i = 0; i < DCPX_NSESS; i++) {
        struct dcpx_sess *s = dcpx_sess(i);
        const struct dcpx_allow_inst *in = dcpx_allow_inst(i);
        struct dcpx_hide_sess *h = &g_hs[i];
        bool ok = true;

        h->pool = dcpx_pool_given(s);
        h->pool_len = h->pool ? DCPX_POOL_SIZE : 0;
        pools += h->pool != 0;
        h->latched = (latched >> i) & 1u;
        if (!h->latched)
            continue; /* a pool nothing mapped into: hidden, its DARTs are not read */
        if (!in)
            continue; /* latched without a table row: incomplete */
        fill_dart(in->dart_dcp, &h->dcp, "dart-dcpext", i, verbose);
        fill_dart(in->dart_disp, &h->disp, "dart-dispext", i, verbose);
        ok = !adt_reg0_range(s->p_asc, &h->mmio[0]) && !adt_reg0_range(s->p_dcp_dart, &h->mmio[1]) && !adt_reg0_range(s->p_disp_dart, &h->mmio[2]);
        h->nmmio = ok ? 3 : 0; /* an ADT without the nodes: incomplete */
    }
    /* both lists only judge what a latched session maps: without one there is nothing to judge, and a full list must not stop the launch */
    int rg = latched ? collect_guest_mmio(&ngm) : 0, rr = latched ? collect_reserved(forbid, nforbid, &nres) : 0;

    if (rg < 0 || rr < 0) {
        g_guarded = false;
        printf("dcpx: hide refused: a list of the plan's inputs is full: guest register pages %u/%u, carveouts %u/%u\n", ngm, HIDE_GMMIO_MAX, nres,
               HIDE_RESV_MAX);
        return -1;
    }
    if (verbose)
        printf("dcpx: hide guest register pages %u/%u\n", ngm, HIDE_GMMIO_MAX);
    env.nguest_mmio = ngm;
    env.nreserved = nres;
    rc = dcpx_hide_build(&g_plan, g_hs, &env);
    g_guarded = false;
    if (rc < 0) {
        if (g_plan.why == DCPX_HW_TOO_MANY) {
            u32 runs = g_plan.nrng_over;

            for (u32 i = 0; i < g_plan.nrng; i++)
                runs += g_plan.rng[i].kind == DCPX_HR_DRAM_PAGE;
            printf("dcpx: hide refused: too many: tables %u/%u ranges %u/%u (leaf-in-carveout pages %u -> runs %u) session %u at 0x%lx, latched mask 0x%x\n",
                   g_plan.ntbl + g_plan.ntbl_over, DCPX_HIDE_MAX_TABLES, g_plan.nrng + g_plan.nrng_over, DCPX_HIDE_MAX_RNG, g_plan.n_leaf_rsv, runs,
                   g_plan.why_sess, g_plan.why_pa, latched);
            return -1;
        }
        printf("dcpx: hide refused: %s (why %u) session %u at 0x%lx, latched mask 0x%x\n", why_name(g_plan.why), g_plan.why, g_plan.why_sess,
               g_plan.why_pa, latched);
        if (g_plan.why == DCPX_HW_MMIO_SHARED)
            for (u32 i = 0; i < ngm && i < HIDE_GMMIO_MAX; i++)
                if (g_gmmio[i].pa < g_plan.why_pa + PG4K && g_plan.why_pa < g_gmmio[i].pa + g_gmmio[i].len)
                    printf("dcpx: hide refused: page 0x%lx shared with %s [0x%lx,0x%lx)\n", g_plan.why_pa, g_gmmio_name[i], g_gmmio[i].pa,
                           g_gmmio[i].pa + g_gmmio[i].len);
        return -1;
    }
    if (!dcpx_hide_launch_ok(&g_plan, dcpx_el2_latched_mask())) {
        printf("dcpx: hide refused: a session latched after the plan was built (plan 0x%x, now 0x%x)\n", g_plan.latched, dcpx_el2_latched_mask());
        return -1;
    }
    for (u32 i = 0; i < g_plan.nrng; i++)
        if (g_plan.rng[i].kind == DCPX_HR_MMIO_PAGE)
            nmmio++;
        else
            ndram++;
    if (verbose)
        printf("dcpx: hide plan: pools %u latched 0x%x planned 0x%x, dram ranges %u, mmio ranges %u, table pages %u, leaves %u (hidden %u, outside %u), "
               "guest register pages %u, carveouts %u: ok\n",
               pools, g_plan.latched, g_plan.planned, ndram, nmmio, g_plan.ntbl, g_plan.n_leaf, g_plan.n_leaf_hidden, g_plan.n_leaf_outside, ngm, nres);
    if (verbose) {
        for (u32 i = 0; i < DCPX_NSESS; i++) {
            u32 runs = 0;

            for (u32 k = 0; k < g_plan.nrng; k++)
                runs += g_plan.rng[k].kind == DCPX_HR_DRAM_PAGE && g_plan.rng[k].sess == i;
            printf("dcpx: hide plan session %u: tables %u leaf-pages %u runs %u\n", i, g_plan.sess_tbl[i], g_plan.sess_rsv[i], runs);
        }
        printf("dcpx: hide plan total: tables %u/%u ranges %u/%u leaf-in-carveout pages %u\n", g_plan.ntbl, DCPX_HIDE_MAX_TABLES, g_plan.nrng,
               DCPX_HIDE_MAX_RNG, g_plan.n_leaf_rsv);
    }
    g_plan_ok = true;
    return 0;
}
