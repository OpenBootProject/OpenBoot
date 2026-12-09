/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * tbmon_dp.c: the DP video verbs of the `tb` monitor command (make TB_DP_VIDEO=1 only; plan tb5-dp v2 sections 2-4):
 *   tb dpx <port> state            read only: the DISPEXT0 / ATC1 PS words, the dcpext0 ASC run bit, both DARTs, walks for free IOVAs
 *   tb dpx <port> attach [flags]   the dcpext0 RTKit / AFK session (src/dcpx/dcpx.c), once per boot; flags 0x10 = endpoint 0x24 too
 *   tb dpx <port> link [flags]     dpin acquire + the port service calls (validate, connectTo, displayRequest) and the responder of the
 *                                  DCP's port calls (Activate, SetLinkRate, Did/WillChange ...), until the DCP syslog reports the
 *                                  training result; flags 0x20 = an unknown port call is answered 0 instead of stopping;
 *                                  flags 0x40 = a second link in the same boot after `tb off` released the first (replug test, U9)
 *   tb dpx <port> mode [WxH@HZ]    framebuffer (colour bars) + get_hpd / lists / set_power / set_mode / swap on disp0-service
 *   tb dpx <port> idle [0]         the idle service's counters; 0 stops the service (diagnosis)
 *   idle service                   from `attach` PASS until `tb off`: the monitor's main loop calls tbmon_dp_idle between commands, which
 *                                  handles the messages already in the dcpext0 mailbox (syslog acks, ioreport acks, AFK rings, the
 *                                  DCP's port calls) with no wait, so the picture does not depend on a running `tb` command
 *   tb tmu <port> read|on          TMU dwords of every router of `tb enum` (config reads, the host's local time too); `on` =
 *                                  obcm_policy_tmu_setup per device router (macOS finishTMUSetup + enableTMU(4): Time Sync off, root
 *                                  time post, parameters, enhanced uni, Time Sync on), TS5 before XDR, each value read back; `tb enum
 *                                  <port>` runs the same setup inside the enumeration by default, before configuration valid (flag
 *                                  20 skips it); `read` stays the diagnostic, `on` the manual form
 *   tb off <port>                  first step (tbmon_dp_off): displayRelease, HPD 0, Deactivate served, dpin released to count 0
 *
 * Port 2 only (XDR A = atc1-dpin0 -> dcpext0); port 1 refused before anything else, port 3 has no rows.
 * Every MMIO access goes through the static accessors below: (1) tbdp_access_check (the default table's port-1 hard deny, then the
 * TB_DP_VIDEO table tbdp_allow_t6050.c with the per-port preconditions in dpx_state), (2) a guarded load / store (exc_guard, sync
 * faults). A refusal prints `TBMON dpx: refused ...` and ends the stage; inside a port call the reply still goes out (retcode 1).
 * All of it is volatile; nothing persistent is written. No fixed delay: every wait is an event with a failure ceiling.
 */
#include <stdarg.h>
#include <string.h>
#include "../../dbg/dbg_config.h"
#include "tbmon_dp.h"
#include "tbdp_allow.h"
#include "../../tbcore/tbcore_ops.h"
#include "../../tbcore/dp_seq.h"
#include "../../tbcore/dp_phyclk.h"
#include "../../tbcore/obcm_pkt.h"
#include "../../tbcore/obcm_enum.h"
#include "../../tbcore/obcm_policy.h"
#include "../../dcpx/dcpx.h"

/* the monitor drives session 0 (dcpext0, XDR A) */
#define DPX_S0 dcpx_sess(0)
#include "../../exception.h"
#include "../../heap_holes.h"
#include "../../memory.h"
#include "../../utils.h"
#include "../../vsprintf.h"
#include <malloc.h>

#define DPX_PORT 2u
#define PS_DISPX0_SYS 0x280600200ull
#define PS_DISPX0_FE 0x280600268ull
#define PS_DISPX0_ADMA 0x280600270ull
#define PS_DISPX0_CPU 0x280600278ull
#define PS_ATC1_DP0 0x2883000b8ull
#define CLKGEN_BASE 0x280000000ull
#define CFGBLK_ATC1 0x2ab200000ull
#define DPIN0_ATC1 0x2a9e50000ull
#define DPXBAR_ATC1 0x2ab24c000ull
#define ASC_BASE 0x2b2e00000ull
#define DART_DCP 0x2b2340000ull
#define DART_DISP 0x2b2300000ull
#define DPTX_WRAP 0x2b2120000ull
#define RUN_BIT 0x10u
#define PS_ACT(v) (((v) >> 4) & 0xfu)
#define OUT_RESERVE 300u

#define T_FIRST_CALL_US 2000000u /* first call 1a / 12 after displayRequest (plan S10) */
#define T_TRAIN_US 5000000u      /* training result after Activate (failure ceiling, plan S11) */
#define T_LINK_US 15000000u      /* whole link stage */
#define T_HINTS_US 3000000u      /* SetDisplayHints before mode (plan S12) */
#define T_DEACT_US 2000000u      /* Deactivate after displayRelease + HPD 0 */
#define PUMP_SLICE_MS 50u
#define NORDER 40u
#define LINK_F_RELINK 0x40u /* `tb dpx 2 link 0x40`: a link after `tb off` released the previous one (W0b, U9) */

static uint16_t dpx_state[TBSVC_NPORTS + 1];

/* ---- output: like tbmon_w (trace lines dropped near the end of the buffer, the verdict never) ---- */
static struct {
    char *p;
    size_t cap, len;
    unsigned dropped;
} O;

static void o_line(int final, const char *line)
{
    size_t n = strlen(line);

    printf("%s\n", line);
    if (!O.p || O.cap < 4)
        return;
    if (!final && O.len + n + 1 + OUT_RESERVE >= O.cap) {
        O.dropped++;
        return;
    }
    if (n > O.cap - 2)
        n = O.cap - 2;
    if (O.len + n + 2 > O.cap)
        O.len = O.cap - n - 2;
    memcpy(O.p + O.len, line, n);
    O.len += n;
    O.p[O.len++] = '\n';
    O.p[O.len] = 0;
}

static void o_vput(int final, const char *fmt, va_list ap)
{
    char b[200];

    vsnprintf(b, sizeof b, fmt, ap);
    o_line(final, b);
}

static void __attribute__((format(printf, 1, 2))) tw(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    o_vput(0, fmt, ap);
    va_end(ap);
}

static void __attribute__((format(printf, 1, 2))) tfinal(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    o_vput(1, fmt, ap);
    va_end(ap);
}

static void o_begin(char *out, size_t cap)
{
    O.p = out;
    O.cap = cap;
    O.len = 0;
    O.dropped = 0;
    if (out && cap)
        out[0] = 0;
}

/* ---- the accessors: the allow check, then one guarded access ---- */
static unsigned refusals;

static int check(uint64_t pa, uint64_t len, unsigned acc)
{
    const struct tbsvc_win *hit = NULL;
    int rc = tbdp_access_check(dpx_state, pa, len, acc, &hit);

    if (rc) {
        refusals++;
        tw("TBMON dpx: refused %d addr=0x%lx len=%lu acc=%s %s", rc, (unsigned long)pa, (unsigned long)len, acc == TBSVC_ACC_R ? "r" : "w",
           hit && hit->name ? hit->name : "-");
    }
    return rc;
}

static int g_rd32(uint64_t pa, uint32_t *v)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;
    uint32_t x;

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

static int g_wr32(uint64_t pa, uint32_t v)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;

    exc_guard = GUARD_SKIP | GUARD_SILENT;
    write32(pa, v);
    sysop("dsb sy");
    sysop("isb");
    exc_guard = saved;
    return exc_count != before ? -1 : 0;
}

static int g_rd64(uint64_t pa, uint64_t *v)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;
    uint64_t x;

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

static int g_wr64(uint64_t pa, uint64_t v)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;

    exc_guard = GUARD_SKIP | GUARD_SILENT;
    write64(pa, v);
    sysop("dsb sy");
    sysop("isb");
    exc_guard = saved;
    return exc_count != before ? -1 : 0;
}

static int dpx_rd32(uint64_t pa, uint32_t *v)
{
    if (check(pa, 4, TBSVC_ACC_R))
        return -1;
    if (g_rd32(pa, v)) {
        tw("TBMON dpx: fault on read 0x%lx", (unsigned long)pa);
        return -1;
    }
    return 0;
}

static int dpx_wr32(uint64_t pa, uint32_t v)
{
    if (check(pa, 4, TBSVC_ACC_W))
        return -1;
    if (g_wr32(pa, v)) {
        tw("TBMON dpx: fault on write 0x%lx", (unsigned long)pa);
        return -1;
    }
    return 0;
}

static int dpx_rd64(uint64_t pa, uint64_t *v)
{
    if (check(pa, 8, TBSVC_ACC_R))
        return -1;
    if (g_rd64(pa, v)) {
        tw("TBMON dpx: fault on read64 0x%lx", (unsigned long)pa);
        return -1;
    }
    return 0;
}

static int dpx_wr64(uint64_t pa, uint64_t v)
{
    if (check(pa, 8, TBSVC_ACC_W))
        return -1;
    if (g_wr64(pa, v)) {
        tw("TBMON dpx: fault on write64 0x%lx", (unsigned long)pa);
        return -1;
    }
    return 0;
}

/* a bounded wait on one word (the event is the bit; the ceiling is a failure bound) */
static int dpx_poll32(uint64_t pa, uint32_t mask, uint32_t want, uint32_t us)
{
    uint64_t end = timeout_calculate(us);
    uint32_t v;

    for (;;) {
        if (dpx_rd32(pa, &v))
            return -2;
        if ((v & mask) == want)
            return 0;
        if (timeout_expired(end))
            return -1;
    }
}

static uint32_t rd_or(uint64_t pa)
{
    uint32_t v = 0xffffffffu;

    dpx_rd32(pa, &v);
    return v;
}

static void dline(const char *s)
{
    o_line(!strncmp(s, "TBV ", 4), s);
}

static const struct dcpx_io io = {dpx_rd32, dpx_wr32, dpx_rd64, dpx_wr64, dline, ASC_BASE, DART_DCP, DART_DISP, "dart,t8110"};

/* ---- tb_ops for dp_seq / dp_phyclk, bound to the same accessors ---- */
static int ops_bad; /* a refused or faulted access inside a tbcore sequence */

static uint32_t op_rd(void *ctx, uint64_t a)
{
    uint32_t v;

    (void)ctx;
    if (dpx_rd32(a, &v)) {
        ops_bad = 1;
        return 0xffffffffu;
    }
    return v;
}

static void op_wr(void *ctx, uint64_t a, uint32_t v)
{
    (void)ctx;
    if (ops_bad) /* nothing more after a refusal */
        return;
    if (dpx_wr32(a, v))
        ops_bad = 1;
    else
        tw("TBMON dpx: w 0x%lx = 0x%08x", (unsigned long)a, v);
}

static int op_poll(void *ctx, uint64_t a, uint32_t mask, uint32_t want, uint32_t us)
{
    int r;

    (void)ctx;
    r = dpx_poll32(a, mask, want, us);
    if (r == -2)
        ops_bad = 1;
    return r ? TB_ERR_TIMEOUT : TB_OK;
}

/* dp_seq's only delay is macOS's IOSleep(5) after the dpxbar bring-up, which has no known readiness bit (plan 4.4, U6) */
static void op_delay(void *ctx, uint32_t us)
{
    (void)ctx;
    udelay(us);
}

static void *op_alloc(void *ctx, size_t n)
{
    (void)ctx;
    return malloc(n);
}

static void op_free(void *ctx, void *p)
{
    (void)ctx;
    free(p);
}

static void op_log(void *ctx, int lvl, const char *fmt, ...)
{
    va_list ap;

    (void)ctx;
    (void)lvl;
    va_start(ap, fmt);
    o_vput(0, fmt, ap);
    va_end(ap);
}

static const struct tb_ops ops = {NULL, op_rd, op_wr, op_poll, op_delay, op_alloc, op_free, op_log, NULL};

/* ---- shared ---- */

static int port_ok(unsigned port, const char *gate)
{
    if (port == 1) {
        tfinal("TBV %s FAIL refused=port1", gate);
        return 0;
    }
    if (port != DPX_PORT) {
        tfinal("TBV %s FAIL refused=port%u (port 2 only: XDR A on atc1-dpin0)", gate, port);
        return 0;
    }
    return 1;
}

static void set_bit(unsigned port, uint16_t bit, int on)
{
    if (on)
        dpx_state[port] |= bit;
    else
        dpx_state[port] &= (uint16_t)~bit;
}

/* ATC_PS from tbmon_w (tb h3k done on the port this boot, cleared by tb off) */
static void sync_atc(unsigned port)
{
    set_bit(port, TBSVC_PRE_ATC_PS, (tbmon_w_steps(port) & 1u) != 0);
}

struct ps {
    uint32_t sys, fe, adma, cpu, x1[4], dp[4];
};

/* a gate input: 1 = read, 0 = refused or faulted (the value is then 0xffffffff and must not open a gate: amendment A2) */
static int rd_ok(uint64_t pa, uint32_t *v)
{
    *v = 0xffffffffu;
    if (dpx_rd32(pa, v)) {
        *v = 0xffffffffu;
        return 0;
    }
    return 1;
}

/* rows 1-12 (no precondition), then DISPX0 and, behind it, RUN (row 20). 0 = DISPX0 and RUN set; a failed read of rows 1-4 keeps
 * both bits clear (-1) */
static int read_gates(unsigned port, struct ps *s, uint32_t *cpuctl, int print)
{
    static const uint64_t x1[4] = {0x280600230ull, 0x2806002d0ull, 0x2806002d8ull, 0x2806002e0ull};
    unsigned i;
    int ok, rd;

    set_bit(port, TBSVC_PRE_DISPX0 | TBSVC_PRE_DCPX0_RUN, 0);
    *cpuctl = 0;
    rd = rd_ok(PS_DISPX0_SYS, &s->sys);
    rd &= rd_ok(PS_DISPX0_FE, &s->fe);
    rd &= rd_ok(PS_DISPX0_ADMA, &s->adma);
    rd &= rd_ok(PS_DISPX0_CPU, &s->cpu);
    for (i = 0; i < 4; i++) {
        s->x1[i] = rd_or(x1[i]);
        s->dp[i] = rd_or(PS_ATC1_DP0 + 8u * i);
    }
    if (print)
        tw("TBMON dpx: ps dispext0 sys %08x fe %08x adma %08x cpu %08x; dispext1 %08x %08x %08x %08x; atc1 dp0-3 %08x %08x %08x %08x",
           s->sys, s->fe, s->adma, s->cpu, s->x1[0], s->x1[1], s->x1[2], s->x1[3], s->dp[0], s->dp[1], s->dp[2], s->dp[3]);
    ok = rd && tbdp_dispx0_ok(s->sys, s->fe, s->cpu);
    set_bit(port, TBSVC_PRE_DISPX0, ok);
    if (!ok)
        return -1;
    if (dpx_rd32(ASC_BASE + 0x44, cpuctl))
        return -2;
    set_bit(port, TBSVC_PRE_DCPX0_RUN, (*cpuctl & RUN_BIT) != 0);
    return (*cpuctl & RUN_BIT) ? 0 : -3;
}

/* ---- tb dpx state ---- */

static void cmd_state(unsigned port)
{
    struct ps s;
    uint32_t ctl = 0, mb[2], dh[2], dp[2], dl[3], de, ph[2], pp[3], pe;
    int r;

    refusals = 0;
    sync_atc(port);
    r = read_gates(port, &s, &ctl, 1);
    if (r == -1) {
        tfinal("TBV DPX STATE FAIL stage=ps sys=%08x fe=%08x cpu=%08x (DISPEXT0 not on: no ASC / DART read)", s.sys, s.fe, s.cpu);
        return;
    }
    if (r == -2 || r == -3) {
        tfinal("TBV DPX STATE FAIL stage=run cpu_control=%08x refusals=%u", ctl, refusals);
        return;
    }
    if (dpx_state[port] & TBSVC_PRE_ATC_PS) {
        uint32_t c[4];
        unsigned i;

        for (i = 0; i < 4; i++)
            c[i] = rd_or(CLKGEN_BASE + 0x58 + 4u * i);
        tw("TBMON dpx: clkgen atc1 dp0-3 %08x %08x %08x %08x", c[0], c[1], c[2], c[3]);
    } else {
        tw("TBMON dpx: clk skipped (no h3k)");
    }
    mb[0] = rd_or(ASC_BASE + 0x8110);
    mb[1] = rd_or(ASC_BASE + 0x8114);
    dh[0] = rd_or(DART_DCP + 0x4);
    dh[1] = rd_or(DART_DCP + 0x8);
    dp[0] = rd_or(DART_DCP + 0x200);
    dp[1] = rd_or(DART_DCP + 0x208);
    de = rd_or(DART_DCP + 0xc00);
    dl[0] = rd_or(DART_DCP + 0x105c);
    dl[1] = rd_or(DART_DCP + 0x145c);
    dl[2] = rd_or(DART_DCP + 0x85c0);
    ph[0] = rd_or(DART_DISP + 0x4);
    ph[1] = rd_or(DART_DISP + 0x8);
    pp[0] = rd_or(DART_DISP + 0x200);
    pp[1] = rd_or(DART_DISP + 0x208);
    pe = rd_or(DART_DISP + 0xc00);
    pp[2] = rd_or(DART_DISP + 0x1000);
    tw("TBMON dpx: asc cpu_control %08x a2i %08x i2a %08x", ctl, mb[0], mb[1]);
    tw("TBMON dpx: dart-dcpext0 hdr %08x %08x protect %08x %08x en %08x tcr23 %08x ttbr23 %08x err23 %08x", dh[0], dh[1], dp[0], dp[1], de,
       dl[0], dl[1], dl[2]);
    tw("TBMON dpx: dart-dispext0 hdr %08x %08x protect %08x %08x en %08x tcr0 %08x ttbr0 %08x", ph[0], ph[1], pp[0], pp[1], pe, pp[2],
       rd_or(DART_DISP + 0x1400));
    r = dcpx_probe(DPX_S0, &io);
    if (r || refusals) {
        tfinal("TBV DPX STATE FAIL stage=probe r=%d refusals=%u", r, refusals);
        return;
    }
    tfinal("TBV DPX STATE PASS sys=%08x fe=%08x cpu=%08x run=%u dp0=%08x protect=%08x/%08x tcr23=%08x ttbr23=%08x tcr0=%08x atc_ps=%u",
           s.sys, s.fe, s.cpu, (ctl & RUN_BIT) ? 1 : 0, s.dp[0], dp[0], pp[0], dl[0], dl[1], pp[2],
           (dpx_state[port] & TBSVC_PRE_ATC_PS) ? 1 : 0);
}

/* ---- the link state: dpin, dpxbar, pclk, the responder ---- */

static struct {
    int inited, acquired_s9, up, activated, first_seen, hints_seen, hpd_pending, hpd_val, train_done, deact_seen, stop, link_pass;
    int link_ran;     /* sticky: S9 ran this boot (one link per boot, tb off does not clear it) */
    int train_by_hpd; /* the success came from "display HPD asserted", not from a DCP "Link training ret=" line */
    int xbar_stuck;   /* sticky: a dpxbar take-down failed this boot, the mux may still be set (no relink, reset first) */
    uint32_t train_ret;
    uint64_t t_act;
    unsigned rate, lanes, ds, calls, nord, flags;
    uint32_t drive[4];
    uint8_t ord[NORDER];
    struct tb_dpin dpin;
    struct tb_dpxbar xbar;
    struct tb_pclk_cfg pc;
    struct tb_dpin_hooks hk;
} LK;

/* the idle service (tbmon_dp_idle): on from `attach` PASS until `tb off` or a session error */
static struct {
    int on;
    uint64_t next_gate, next_line, last_line, t_on;
    uint32_t msgs, syslog, calls; /* dcpx_info counts at the last progress line */
    unsigned stops, hpds;
} SV;

static int hk_start(void *ctx)
{
    uint32_t v;

    (void)ctx;
    if (dpx_rd32(DPIN0_ATC1 + TB_DPIN_HPD_STATUS, &v))
        return TB_ERR_INVAL;
    tw("TBMON dpx: start_using_tunnel dpin 0x00 = %08x (HPD level %u)", v, (v >> 2) & 1);
    return (v & TB_DPIN_HPD_LEVEL) ? TB_OK : TB_DP_ERR_NOHPD;
}

static int hk_open(void *ctx, unsigned option)
{
    int r;

    (void)ctx;
    ops_bad = 0;
    r = tb_dp_phyclk_init_tunnel(&ops, &LK.pc, 1);
    tw("TBMON dpx: open_phy_tunnel(%u) pclk1 off r=%d cfgblk +14 %08x +18 %08x +1c %08x", option, r, rd_or(CFGBLK_ATC1 + 0x14),
       rd_or(CFGBLK_ATC1 + 0x18), rd_or(CFGBLK_ATC1 + 0x1c));
    return ops_bad ? TB_ERR_INVAL : r;
}

static void hk_stop(void *ctx)
{
    (void)ctx;
}

static void hk_close(void *ctx)
{
    int r;

    (void)ctx;
    r = tb_dp_phyclk_init_tunnel(&ops, &LK.pc, 1);
    tw("TBMON dpx: close_phy_tunnel pclk1 off r=%d", r);
}

static int lk_init(void)
{
    unsigned i;

    if (LK.inited)
        return 0;
    if (tb_dp_dpin_pa(1, 0) != DPIN0_ATC1 || tb_dp_dpxbar_pa(1) != DPXBAR_ATC1) {
        tw("TBMON dpx: dp_seq addresses differ from the table rows");
        return -1;
    }
    LK.pc.atc = 1;
    LK.pc.clkgen = CLKGEN_BASE;
    LK.pc.cfgblk = CFGBLK_ATC1;
    for (i = 0; i < 4; i++)
        LK.pc.ps_dp[i] = PS_ATC1_DP0 + 8u * i;
    LK.hk.start_using_tunnel = hk_start;
    LK.hk.open_phy_tunnel = hk_open;
    LK.hk.stop_using_tunnel = hk_stop;
    LK.hk.close_phy_tunnel = hk_close;
    if (tb_dpin_init(&LK.dpin, &ops, &LK.hk, DPIN0_ATC1, 1, 0) || tb_dpxbar_init(&LK.xbar, &ops, DPXBAR_ATC1, 1))
        return -1;
    LK.inited = 1;
    return 0;
}

static void xbar_dump(const char *tag)
{
    uint32_t v[20];
    unsigned i;

    for (i = 0; i < 20; i++)
        v[i] = rd_or(DPXBAR_ATC1 + 4u * i);
    tw("TBMON dpx: %s dpxbar 00-24 %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", tag, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7],
       v[8], v[9]);
    tw("TBMON dpx: %s dpxbar 28-4c %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x sta %08x %08x %08x %08x", tag, v[10], v[11], v[12],
       v[13], v[14], v[15], v[16], v[17], v[18], v[19], rd_or(DPXBAR_ATC1 + 0x800), rd_or(DPXBAR_ATC1 + 0x804), rd_or(DPXBAR_ATC1 + 0x818),
       rd_or(DPXBAR_ATC1 + 0x82c));
}

static void dpin_dump(const char *tag)
{
    tw("TBMON dpx: %s dpin0 00-10 %08x %08x %08x %08x %08x use %u", tag, rd_or(DPIN0_ATC1), rd_or(DPIN0_ATC1 + 4), rd_or(DPIN0_ATC1 + 8),
       rd_or(DPIN0_ATC1 + 0xc), rd_or(DPIN0_ATC1 + 0x10), LK.dpin.tunnel_use);
}

static int rate_ok(unsigned r)
{
    return r == 0 || r == 0x06 || r == 0x0a || r == 0x14 || r == 0x1e;
}

/* the DCP -> AP port calls (plan 4.4 responder table; reply layout dcpx_call_reply) */
static int on_call(void *ctx, const struct dcpx_call *c, struct dcpx_answer *a)
{
    int hw = 0, unknown = 0;
    unsigned r;

    (void)ctx;
    ops_bad = 0;
    LK.calls++;
    if (LK.nord < NORDER)
        LK.ord[LK.nord++] = (uint8_t)c->id;
    a->retcode = 0;
    switch (c->id) {
        case DCPX_PC_ACTIVATE:
            hw = tb_dpin_tunnel_acquire(&LK.dpin);
            if (!hw)
                hw = tb_dpxbar_connect(&LK.xbar, &LK.dpin, 0, 0);
            if (!hw && !ops_bad)
                hw = tb_dpin_make_active(&LK.dpin, 1);
            LK.activated = 1;
            LK.t_act = get_ticks();
            LK.hpd_pending = 1;
            LK.hpd_val = 1;
            tw("TBMON dpx: Activate hw=%d xbar44 %08x dpin0c %08x dpin10 %08x", hw, rd_or(DPXBAR_ATC1 + 0x44), rd_or(DPIN0_ATC1 + 0xc),
               rd_or(DPIN0_ATC1 + 0x10));
            break;
        case DCPX_PC_DEACTIVATE:
            hw = tb_dpin_make_active(&LK.dpin, 0);
            if (LK.up && !ops_bad) {
                int h2 = tb_dpxbar_take_down(&LK.xbar, &LK.dpin, 0, 0);

                LK.up = 0;
                LK.xbar_stuck |= h2 != 0;
                hw = hw ? hw : h2;
            }
            if (LK.dpin.tunnel_use > 1 && !ops_bad) {
                int h3 = tb_dpin_tunnel_release(&LK.dpin);

                hw = hw ? hw : h3;
            }
            LK.deact_seen = 1;
            tw("TBMON dpx: Deactivate hw=%d use %u", hw, LK.dpin.tunnel_use);
            break;
        case DCPX_PC_SET_HINTS:
            LK.hints_seen = 1;
            a->main_ufp = 0;
            a->peer_ufp = 0;
            a->status = 0;
            break;
        case DCPX_PC_WILL_CHANGE:
            if (LK.up) {
                hw = tb_dpxbar_take_down(&LK.xbar, &LK.dpin, 0, 0);
                LK.up = 0;
                LK.xbar_stuck |= hw != 0;
            }
            tw("TBMON dpx: WillChange hw=%d sta800 %08x", hw, rd_or(DPXBAR_ATC1 + 0x800));
            break;
        case DCPX_PC_SET_RATE:
            r = dcpx_call_u8(c, 0x10, 0xff);
            a->value = r;
            if (!rate_ok(r)) {
                tw("TBMON dpx: SetLinkRate 0x%x refused (first light: 0, 6, 0x0a, 0x14, 0x1e)", r);
                a->retcode = 1;
                break;
            }
            tw("TBMON dpx: SetLinkRate 0x%x before clkgen58 %08x cfg14 %08x cfg18 %08x cfg1c %08x dp0 %08x", r, rd_or(CLKGEN_BASE + 0x58),
               rd_or(CFGBLK_ATC1 + 0x14), rd_or(CFGBLK_ATC1 + 0x18), rd_or(CFGBLK_ATC1 + 0x1c), rd_or(PS_ATC1_DP0));
            hw = tb_dp_phyclk_set(&ops, &LK.pc, 1, r);
            if (!hw && !ops_bad) {
                tb_dpxbar_pclk_ready(&LK.xbar, 1, r != 0);
                LK.rate = r;
            }
            tw("TBMON dpx: SetLinkRate 0x%x hw=%d after clkgen58 %08x cfg14 %08x cfg18 %08x cfg1c %08x", r, hw, rd_or(CLKGEN_BASE + 0x58),
               rd_or(CFGBLK_ATC1 + 0x14), rd_or(CFGBLK_ATC1 + 0x18), rd_or(CFGBLK_ATC1 + 0x1c));
            break;
        case DCPX_PC_GET_RATE:
            a->value = LK.rate;
            break;
        case DCPX_PC_DID_CHANGE:
            if (!LK.rate) { /* the link went down (SetLinkRate 0 after WillChange, HW tb5dp-h2h5-a): no pixel clock, nothing to bring up */
                tw("TBMON dpx: DidChange at rate 0: no bring-up");
                break;
            }
            hw = tb_dpxbar_bring_up(&LK.xbar, &LK.dpin, 0, 0, LK.rate);
            if (!hw && !ops_bad) {
                LK.up = 1;
                hw = tb_dpin_make_active(&LK.dpin, 1);
            }
            tw("TBMON dpx: DidChange rate 0x%x hw=%d warnings 0x%x", LK.rate, hw, LK.xbar.warnings);
            xbar_dump("did");
            break;
        case DCPX_PC_GET_SUPPORTS_HPD:
            a->value = 1;
            break;
        case DCPX_PC_GET_MAX_RATE:
            a->value = 0x1e;
            break;
        case DCPX_PC_GET_MAX_LANES:
            a->value = 4;
            break;
        case DCPX_PC_GET_SUPPORTS_DS:
            a->value = 0;
            break;
        case DCPX_PC_GET_MAX_DRIVE:
            a->value = 3; /* m1n1's {3, 3}; DPIN has no override (L 4.2, UNKNOWN real value) */
            break;
        case DCPX_PC_SET_DRIVE: {
            unsigned i;

            for (i = 0; i < 4; i++)
                LK.drive[i] = dcpx_call_u32(c, 0x20 + 4 * i, 0);
            break;
        }
        case DCPX_PC_GET_DRIVE:
            a->value = LK.drive[0] | ((uint64_t)LK.drive[1] << 32);
            break;
        case DCPX_PC_SET_LANES:
            LK.lanes = dcpx_call_u32(c, 0x10, 0);
            a->value = LK.lanes;
            break;
        case DCPX_PC_GET_LANES:
            a->value = LK.lanes;
            break;
        case DCPX_PC_SET_DS:
            LK.ds = dcpx_call_u32(c, 0x10, 0);
            break;
        case DCPX_PC_GET_DS:
            a->value = LK.ds;
            break;
        case DCPX_PC_GET_LANE_MAP:
        case DCPX_PC_SET_LANE_MAP:
        case DCPX_PC_GET_VDM:
            a->value = 0;
            break;
        case DCPX_PC_FORCE_HPD:
            LK.hpd_pending = 1;
            LK.hpd_val = 1;
            break;
        case DCPX_PC_INACTIVE_SINK:
        case DCPX_PC_NOT_RESPONDING:
        case DCPX_PC_BUSY_TIMEOUT:
        case DCPX_PC_NOT_STARTED:
        case DCPX_PC_SET_RESOURCE:
            break;
        default:
            unknown = 1;
            break;
    }
    LK.first_seen = 1; /* H0 order starts 1a, 12; any call shows that displayRequest reached the port */
    tw("TBMON dpx: call %x %s len %u hdr 0x%x -> ret %u value 0x%lx%s", c->id, dcpx_call_name(c->id), c->len, c->hdr, a->retcode,
       (unsigned long)a->value, unknown ? " UNKNOWN" : "");
    if (unknown && !(LK.flags & DCPX_F_ECHO)) {
        a->retcode = 1;
        LK.stop = 1;
        return -1;
    }
    if (hw || ops_bad) {
        tw("TBMON dpx: call %x action failed hw=%d refused=%d: reply retcode 1, stage stops", c->id, hw, ops_bad);
        a->retcode = 1;
        LK.stop = 1;
        return -1;
    }
    return 0;
}

static unsigned hexval(const char *s, unsigned *ok)
{
    unsigned v = 0, n = 0;

    for (; n < 8; s++, n++) {
        char ch = *s;

        if (ch >= '0' && ch <= '9')
            v = v * 16 + (unsigned)(ch - '0');
        else if (ch >= 'a' && ch <= 'f')
            v = v * 16 + (unsigned)(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F')
            v = v * 16 + (unsigned)(ch - 'A' + 10);
        else
            break;
    }
    *ok = n != 0;
    return v;
}

static const char *find(const char *h, const char *n)
{
    size_t k = strlen(n);

    for (; *h; h++)
        if (!strncmp(h, n, k))
            return h + k;
    return NULL;
}

/* the DCP's own training verdict is the success event of the link stage (plan S11 end) */
static void on_syslog(void *ctx, const char *line)
{
    const char *p = find(line, "Link training ret=0x");
    unsigned ok;

    (void)ctx;
    if (p) {
        LK.train_ret = hexval(p, &ok);
        if (ok)
            LK.train_done = 1;
        return;
    }
    /* this firmware prints no training line; after the training calls it reports the sink plugged (HW tb5dp-h2h5-a:
     * "plug_gated: display HPD asserted." after DidChange at rate 0x1e and the drive-setting pairs) */
    if (find(line, "display HPD asserted") && LK.up && LK.rate) {
        LK.train_by_hpd = 1;
        LK.train_done = 1;
    }
}

static const struct dcpx_handler handler = {NULL, on_call, on_syslog};

static bool lk_event(void *c)
{
    (void)c;
    return LK.hpd_pending || LK.train_done || LK.stop;
}

static void ord_str(char *b, size_t cap)
{
    size_t k = 0;
    unsigned i;

    b[0] = 0;
    for (i = 0; i < LK.nord && k + 4 < cap; i++)
        k += (size_t)snprintf(b + k, cap - k, "%s%x", i ? "," : "", LK.ord[i]);
}

static int send_hpd(int v)
{
    int r = dcpx_port_send(DPX_S0, DCPX_AP_HPD, 0, v, NULL);

    tw("TBMON dpx: hpd(%d) r=%d", v, r);
    return r;
}

static void cmd_attach(unsigned port, unsigned flags)
{
    struct ps s;
    uint32_t ctl;
    const struct dcpx_info *in;
    int r;

    refusals = 0;
    sync_atc(port);
    if (dcpx_info(DPX_S0)->attach_rc == 1) {
        r = read_gates(port, &s, &ctl, 1);
        if (r) {
            tfinal("TBV DPX ATTACH FAIL stage=gates r=%d sys=%08x fe=%08x cpu=%08x cpu_control=%08x", r, s.sys, s.fe, s.cpu, ctl);
            return;
        }
    }
    r = dcpx_attach(DPX_S0, &io, &handler, flags);
    in = dcpx_info(DPX_S0);
    if (r) {
        tfinal("TBV DPX ATTACH FAIL rc=%d why=%s refusals=%u crashed=%u", r, dcpx_why(DPX_S0), refusals, dcpx_crashed(DPX_S0));
        return;
    }
    if (!SV.on) {
        memset(&SV, 0, sizeof SV);
        SV.on = 1;
        SV.t_on = get_ticks();
    }
    tfinal("TBV DPX ATTACH PASS epmap=%08x,%08x port_ep=0x%x port_ch=%d disp_ch=%d pool=0x%lx iova=0x%lx tables=%u syslog=%u protect=%08x/%08x",
           in->epmap[0], in->epmap[1], in->port_ep, in->port_ch, in->disp_ch, (unsigned long)in->pool, (unsigned long)in->pool_iova,
           in->tables, in->syslog_lines, in->protect_dcp, in->protect_disp);
}

/* plan 2.1: the preconditions are read again at the start of every stage after attach; 0 = DISPX0 and RUN still hold */
static int gates_again(unsigned port, const char *what)
{
    struct ps s;
    uint32_t ctl;
    int r = read_gates(port, &s, &ctl, 0);

    if (r)
        tw("TBMON dpx: %s: gates r=%d sys=%08x fe=%08x cpu=%08x cpu_control=%08x", what, r, s.sys, s.fe, s.cpu, ctl);
    return r;
}

static void link_fail(const char *stage, int r)
{
    char o[3 * NORDER + 4];

    ord_str(o, sizeof o);
    tfinal("TBV DPX LINK FAIL stage=%s r=%d why=%s calls=%u order=%s rate=0x%x use=%u refusals=%u crashed=%u", stage, r, dcpx_why(DPX_S0), LK.calls,
           o, LK.rate, LK.dpin.tunnel_use, refusals, dcpx_crashed(DPX_S0));
}

static void cmd_link(unsigned port, unsigned flags)
{
    unsigned ha = 0;
    uint32_t cs2 = 0, v04, v00, pclk, e[2];
    uint64_t word, end_all, end_first;
    int r;
    char o[3 * NORDER + 4];

    refusals = 0;
    sync_atc(port);
    if (dcpx_info(DPX_S0)->attach_rc != 0) {
        tfinal("TBV DPX LINK FAIL stage=attach refused=E_PRECOND (tb dpx 2 attach first)");
        return;
    }
    if ((r = gates_again(port, "link"))) {
        tfinal("TBV DPX LINK FAIL stage=gates refused=E_PRECOND r=%d", r);
        return;
    }
    if (tbmon_w_dpaux_ran(port)) {
        tfinal("TBV DPX LINK FAIL stage=dpaux refused=E_PRECOND (tb dpaux ran this boot: dpxbar 0x44 left at mux 9; reset first)");
        return;
    }
    if (LK.link_ran && LK.xbar_stuck) {
        tfinal("TBV DPX LINK FAIL stage=again refused (a dpxbar take-down failed this boot, the mux may still be set: reset first)");
        return;
    }
    if (LK.link_ran && (!(flags & LINK_F_RELINK) || LK.acquired_s9 || LK.up || LK.dpin.tunnel_use)) {
        tfinal("TBV DPX LINK FAIL stage=again refused (one link per boot; tb off 2 then reset, or tb off 2, bring-up, link flag 0x40)");
        return;
    }
    if (LK.link_ran)
        tw("TBMON dpx: relink (flag 0x40): second link this boot, tb off released the first");
    if (!(dpx_state[port] & TBSVC_PRE_ATC_PS)) {
        tfinal("TBV DPX LINK FAIL stage=atc refused=E_PRECOND (tb h3k 2 not done)");
        return;
    }
    if (tbmon_w_dp_tunnel(port, &ha, &cs2) != 1) {
        tfinal("TBV DPX LINK FAIL stage=tunnel refused=E_PRECOND dp_in=a%u cs2=%08x (tb tun 2 204 with HPD first)", ha, cs2);
        return;
    }
    if (lk_init()) {
        tfinal("TBV DPX LINK FAIL stage=init");
        return;
    }
    memset(LK.ord, 0, sizeof LK.ord);
    LK.nord = LK.calls = 0;
    LK.flags = flags;
    LK.stop = LK.train_done = LK.first_seen = LK.activated = 0;
    LK.hints_seen = LK.deact_seen = LK.train_by_hpd = 0;
    LK.train_ret = 0;
    LK.rate = LK.lanes = 0;
    tw("TBMON dpx: tunnel up dp_in a%u cs2 %08x: PRE_TUNNEL set", ha, cs2);
    set_bit(port, TBSVC_PRE_TUNNEL, 1);

    /* S9: acquire (start_using_tunnel, pclk1 off, dpin 0x08 |= 3), then the pending dpin IRQ bits cleared (W1C 0x04 only, amendment A3) */
    dpin_dump("pre");
    ops_bad = 0;
    r = tb_dpin_tunnel_acquire(&LK.dpin);
    if (r || ops_bad) {
        set_bit(port, TBSVC_PRE_TUNNEL, LK.dpin.tunnel_use != 0);
        link_fail("acquire", r ? r : -1);
        return;
    }
    LK.acquired_s9 = LK.link_ran = 1;
    v04 = rd_or(DPIN0_ATC1 + TB_DPIN_IRQ_STATUS);
    v00 = rd_or(DPIN0_ATC1 + TB_DPIN_HPD_STATUS);
    if (v04 && v04 != 0xffffffffu && dpx_wr32(DPIN0_ATC1 + TB_DPIN_IRQ_STATUS, v04)) {
        link_fail("irq-w1c", -1);
        return;
    }
    tw("TBMON dpx: dpin irq 0x04 %08x (W1C) hpd 0x00 %08x", v04, v00);
    dpin_dump("s9");
    if (!rd_ok(PS_ATC1_DP0, &pclk) || PS_ACT(pclk) != 0xf) {
        link_fail("pclk-gate", -1);
        return;
    }

    /* S10: validateConnection, connectTo, displayRequest */
    if (tb_dp_connect_to_word(1, 0, 0, &word)) {
        link_fail("word", -1);
        return;
    }
    end_all = timeout_calculate(T_LINK_US);
    r = dcpx_port_send(DPX_S0, DCPX_AP_VALIDATE, word, 0, NULL);
    tw("TBMON dpx: validateConnection(0x%08x/0x%08x) r=%d", (uint32_t)word, (uint32_t)(word >> 32), r);
    if (r) {
        link_fail("validate", r);
        return;
    }
    r = dcpx_port_send(DPX_S0, DCPX_AP_CONNECT_TO, word, 0, NULL);
    tw("TBMON dpx: connectTo r=%d", r);
    if (r) {
        link_fail("connectTo", r);
        return;
    }
    tw("TBMON dpx: synchronousChangeDPTXPowerStateTo(1) not sent (U11: wire form unknown)");
    r = dcpx_port_send(DPX_S0, DCPX_AP_DISPLAY_REQUEST, 0, 0, NULL);
    tw("TBMON dpx: displayRequest r=%d", r);
    if (r) {
        link_fail("displayRequest", r);
        return;
    }
    end_first = timeout_calculate(T_FIRST_CALL_US);

    /* S11: serve the calls until the DCP reports the training result */
    for (;;) {
        if (LK.hpd_pending) {
            LK.hpd_pending = 0;
            r = send_hpd(LK.hpd_val);
            if (r) {
                link_fail("hpd", r);
                return;
            }
            continue;
        }
        if (LK.stop) {
            link_fail("call", -1);
            return;
        }
        if (LK.train_done)
            break;
        if (!LK.first_seen && timeout_expired(end_first)) {
            link_fail("no call 1a/12 within 2 s", 0);
            return;
        }
        if (LK.activated && ticks_to_usecs(get_ticks() - LK.t_act) > T_TRAIN_US) {
            link_fail("training end not observed", 0);
            return;
        }
        if (timeout_expired(end_all)) {
            link_fail("ceiling", 0);
            return;
        }
        r = dcpx_pump(DPX_S0, PUMP_SLICE_MS, lk_event, NULL);
        if (r < 0 && !LK.stop) {
            link_fail("pump", r);
            return;
        }
    }
    xbar_dump("link");
    dpin_dump("link");
    tw("TBMON dpx: dptx_cio_wrap 00-1c %08x %08x %08x %08x %08x %08x %08x %08x", rd_or(DPTX_WRAP), rd_or(DPTX_WRAP + 4), rd_or(DPTX_WRAP + 8),
       rd_or(DPTX_WRAP + 0xc), rd_or(DPTX_WRAP + 0x10), rd_or(DPTX_WRAP + 0x14), rd_or(DPTX_WRAP + 0x18), rd_or(DPTX_WRAP + 0x1c));
    e[0] = rd_or(DART_DCP + 0x85c0);
    e[1] = rd_or(DART_DISP + 0x8000);
    ord_str(o, sizeof o);
    LK.link_pass = LK.train_by_hpd || LK.train_ret == 0;
    if (LK.link_pass && (flags & LINK_F_RELINK) && !SV.on && dcpx_info(DPX_S0)->attach_rc == 0 && !dcpx_crashed(DPX_S0)) {
        memset(&SV, 0, sizeof SV); /* tb off ended the idle service with the previous link; the session itself stayed attached */
        SV.on = 1;
        SV.t_on = get_ticks();
        tw("TBMON dpx: relink: idle service on again");
    }
    if (LK.train_by_hpd) /* this firmware reports no training return value: the source of the verdict is printed instead of a value */
        tfinal("TBV DPX LINK PASS train=hpd-asserted rate=0x%x lanes=%u calls=%u order=%s use=%u dart_err=%08x/%08x refusals=%u", LK.rate,
               LK.lanes, LK.calls, o, LK.dpin.tunnel_use, e[0], e[1], refusals);
    else
        tfinal("TBV DPX LINK %s train=dcp train_ret=0x%08x rate=0x%x lanes=%u calls=%u order=%s use=%u dart_err=%08x/%08x refusals=%u",
               LK.link_pass ? "PASS" : "FAIL stage=training", LK.train_ret, LK.rate, LK.lanes, LK.calls, o, LK.dpin.tunnel_use, e[0], e[1],
               refusals);
}

static bool hints_seen(void *c)
{
    (void)c;
    return LK.hints_seen || LK.stop;
}

static uint32_t parse_u(const char **p)
{
    uint32_t v = 0;

    while (**p && (**p < '0' || **p > '9')) /* `1920x1080@60` (one word: the monitor's `tb` takes 4 words) or `1920 1080 60` */
        (*p)++;
    for (; **p >= '0' && **p <= '9'; (*p)++) /* saturates: an over-long number becomes 0xffffffff, which cmd_mode's bounds refuse */
        v = v > 100000000u ? 0xffffffffu : v * 10 + (uint32_t)(**p - '0');
    return v;
}

/* the bounds of `tb dpx 2 mode` arguments, before any size is computed from them (32-bit stride, EL2 heap) */
#define MODE_MAX_W 8192u
#define MODE_MAX_H 8192u
#define MODE_MAX_HZ 240u

static void bars(uint8_t *fb, uint32_t w, uint32_t h, uint32_t stride)
{
    static const uint32_t col[8] = {0xffffffff, 0xff00ffff, 0xffffff00, 0xff00ff00, 0xffff00ff, 0xff0000ff, 0xffff0000, 0xff000000};
    uint32_t y, x;

    for (y = 0; y < h; y++) {
        uint32_t *row = (uint32_t *)(fb + (uint64_t)y * stride);

        for (x = 0; x < w; x++)
            row[x] = col[(x * 8) / w];
    }
}

static void cmd_mode(unsigned port, const char *args)
{
    uint32_t w = parse_u(&args), h = parse_u(&args), hz = parse_u(&args), stride;
    uint64_t len, end;
    uint8_t *fb;
    int r;

    refusals = 0;
    if (!w || !h || !hz) {
        w = 1920;
        h = 1080;
        hz = 60;
    }
    if (w > MODE_MAX_W || h > MODE_MAX_H || hz > MODE_MAX_HZ) {
        tfinal("TBV DPX MODE FAIL stage=args %ux%u@%u refused (at most %ux%u@%u)", w, h, hz, MODE_MAX_W, MODE_MAX_H, MODE_MAX_HZ);
        return;
    }
    if (!LK.link_pass) {
        tfinal("TBV DPX MODE FAIL stage=link refused=E_PRECOND (tb dpx 2 link PASS first)");
        return;
    }
    if ((r = gates_again(port, "mode"))) {
        tfinal("TBV DPX MODE FAIL stage=gates refused=E_PRECOND r=%d", r);
        return;
    }
    end = timeout_calculate(T_HINTS_US);
    while (!LK.hints_seen && !timeout_expired(end) && !LK.stop) {
        r = dcpx_pump(DPX_S0, PUMP_SLICE_MS, hints_seen, NULL);
        if (LK.hpd_pending) {
            LK.hpd_pending = 0;
            send_hpd(LK.hpd_val);
        }
        if (r < 0)
            break;
    }
    if (!LK.hints_seen) {
        tfinal("TBV DPX MODE FAIL stage=hints (no SetDisplayHints within 3 s)");
        return;
    }
    stride = w * 4;
    len = ALIGN_UP((uint64_t)stride * h, 2ull << 20);
    if (len > (64ull << 20)) {
        tfinal("TBV DPX MODE FAIL stage=args %ux%u too large", w, h);
        return;
    }
    fb = memalign(2ull << 20, len);
    if (!fb || ((uint64_t)fb & ((2ull << 20) - 1)) || heap_holes_skip((uintptr_t)fb, len, 2ull << 20) != (uintptr_t)fb) {
        tfinal("TBV DPX MODE FAIL stage=fb alloc %p len 0x%lx", fb, (unsigned long)len);
        return;
    }
    memset(fb, 0, len);
    bars(fb, w, h, stride);
    dc_civac_range(fb, len);
    tw("TBMON dpx: fb 0x%lx len 0x%lx %ux%u@%u stride %u", (unsigned long)fb, (unsigned long)len, w, h, hz, stride);
    r = dcpx_mode(DPX_S0, (uint64_t)fb, len, w, h, hz, stride);
    if (r) { /* the framebuffer stays allocated: the DCP may hold a mapping of it */
        tfinal("TBV DPX MODE FAIL step=%d why=%s refusals=%u crashed=%u dart_err=%08x/%08x", r, dcpx_why(DPX_S0), refusals, dcpx_crashed(DPX_S0),
               rd_or(DART_DCP + 0x85c0), rd_or(DART_DISP + 0x8000));
        return;
    }
    tfinal("TBV DPX MODE PASS %ux%u@%u fb=0x%lx iova=0x%lx calls=%u dart_err=%08x/%08x (picture: visual check by the owner)", w, h, hz,
           (unsigned long)fb, (unsigned long)dcpx_info(DPX_S0)->fb_iova, LK.calls, rd_or(DART_DCP + 0x85c0), rd_or(DART_DISP + 0x8000));
}

static bool deact(void *c)
{
    (void)c;
    return LK.deact_seen || LK.stop;
}

int tbmon_dp_off(unsigned port, char *line, size_t cap)
{
    int r7 = 0, r8 = 0, rr = 0, gr;
    uint64_t end;
    char *saved_p = O.p;

    if (port == DPX_PORT)
        SV.on = 0; /* the idle service ends with the session's port; tb off powers the ATC down */
    if (port != DPX_PORT || !LK.acquired_s9) {
        snprintf(line, cap, "dpx: no DP video session on port %u", port);
        return 0;
    }
    O.p = NULL; /* console only: the caller's buffer belongs to tbmon_w */
    LK.stop = 0;
    gr = gates_again(port, "off"); /* the DCP sends need DISPX0 and RUN; without them only the dpin / dpxbar release runs */
    if (!gr && dcpx_info(DPX_S0)->attach_rc == 0 && !dcpx_crashed(DPX_S0)) {
        r7 = dcpx_port_send(DPX_S0, DCPX_AP_DISPLAY_RELEASE, 0, 0, NULL);
        r8 = dcpx_port_send(DPX_S0, DCPX_AP_HPD, 0, 0, NULL);
        end = timeout_calculate(T_DEACT_US);
        while (!LK.deact_seen && !LK.stop && !timeout_expired(end))
            if (dcpx_pump(DPX_S0, PUMP_SLICE_MS, deact, NULL) < 0)
                break;
    }
    if (LK.up) {
        ops_bad = 0;
        rr = tb_dpxbar_take_down(&LK.xbar, &LK.dpin, 0, 0);
        LK.up = 0;
        LK.xbar_stuck |= rr != 0;
    }
    while (LK.dpin.tunnel_use) {
        ops_bad = 0;
        if (tb_dpin_tunnel_release(&LK.dpin) || ops_bad) {
            rr = rr ? rr : -1;
            break;
        }
    }
    if (!LK.dpin.tunnel_use)
        set_bit(port, TBSVC_PRE_TUNNEL, 0);
    LK.acquired_s9 = 0;
    LK.link_pass = 0;
    O.p = saved_p;
    snprintf(line, cap, "dpx: gates r=%d displayRelease r=%d hpd0 r=%d why=%s deactivate=%u take-down/release r=%d use=%u pre_tunnel=%u (latch stays: reset before a guest)",
             gr, r7, r8, (r7 || r8) ? dcpx_why(DPX_S0) : "-", LK.deact_seen, rr, LK.dpin.tunnel_use, (dpx_state[port] & TBSVC_PRE_TUNNEL) ? 1 : 0);
    return rr ? -1 : 0;
}

/* ---- the idle service ---- */

#define IDLE_MAX_MSGS 16u     /* bound of one pass: the main loop's other duties run between passes */
#define IDLE_GATE_US 1000000u /* DISPX0 / RUN read again once a second; a gate that drops ends the service before a mailbox access */
#define IDLE_LINE_US 5000000u /* a progress line at most every 5 s when the DCP did something, every 30 s when it did not */
#define IDLE_QUIET_US 30000000u

static unsigned long secs_since(uint64_t t)
{
    return (unsigned long)(ticks_to_usecs(get_ticks() - t) / 1000000u);
}

static void idle_end(const char *why, int r)
{
    const struct dcpx_info *in = dcpx_info(DPX_S0);

    SV.on = 0;
    tw("TBMON dpx idle: service ended (%s r=%d why=%s) after %lus msgs=%u syslog=%u calls=%u", why, r, dcpx_why(DPX_S0), secs_since(SV.t_on), in->msgs,
       in->syslog_lines, in->calls);
}

void tbmon_dp_idle(void)
{
    const struct dcpx_info *in;
    char *saved_p;
    int r;

    if (!SV.on)
        return;
    saved_p = O.p;
    O.p = NULL; /* console only: no command is running */
    if (timeout_expired(SV.next_gate)) {
        r = gates_again(DPX_PORT, "idle");
        SV.next_gate = timeout_calculate(IDLE_GATE_US);
        if (r) {
            idle_end("gates", r);
            O.p = saved_p;
            return;
        }
    }
    LK.stop = 0;
    r = dcpx_service(DPX_S0, IDLE_MAX_MSGS);
    if (LK.stop) { /* a port call the responder refused or could not serve: its reply (retcode 1) went out; the service goes on */
        SV.stops++;
        LK.stop = 0;
    }
    if (r < 0) {
        idle_end(dcpx_crashed(DPX_S0) ? "crash" : "session", r);
    } else if (LK.hpd_pending) {
        LK.hpd_pending = 0;
        SV.hpds++;
        send_hpd(LK.hpd_val);
    }
    in = dcpx_info(DPX_S0);
    if (SV.on && timeout_expired(SV.next_line)) {
        if (in->msgs != SV.msgs || !SV.last_line || ticks_to_usecs(get_ticks() - SV.last_line) >= IDLE_QUIET_US) {
            tw("TBMON dpx idle: t=%lus msgs=%u (+%u) syslog=%u (+%u) calls=%u (+%u) hpd_sent=%u call_stops=%u", secs_since(SV.t_on), in->msgs,
               in->msgs - SV.msgs, in->syslog_lines, in->syslog_lines - SV.syslog, in->calls, in->calls - SV.calls, SV.hpds, SV.stops);
            SV.msgs = in->msgs;
            SV.syslog = in->syslog_lines;
            SV.calls = in->calls;
            SV.last_line = get_ticks();
        }
        SV.next_line = timeout_calculate(IDLE_LINE_US);
    }
    O.p = saved_p;
}

static void cmd_idle(const char *args)
{
    const struct dcpx_info *in = dcpx_info(DPX_S0);
    unsigned ok, v;

    while (*args == ' ' || *args == '\t')
        args++;
    v = hexval(args, &ok);
    if (ok && v == 0 && SV.on)
        idle_end("tb dpx 2 idle 0", 0);
    tfinal("TBV DPX IDLE %s t=%lus msgs=%u syslog=%u calls=%u hpd_sent=%u call_stops=%u attach_rc=%d", SV.on ? "ON" : "OFF",
           SV.t_on ? secs_since(SV.t_on) : 0ul, in->msgs, in->syslog_lines, in->calls, SV.hpds, SV.stops, in->attach_rc);
}

/* ---- tb tmu ---- */

static int adp_cap(struct obcm_cfg *cfg, uint64_t route, unsigned adp, unsigned id, unsigned *off)
{
    uint32_t v;
    unsigned ptr, k;
    int r = obcm_cfg_read(cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, OBCM_ADP_CS_1, 1, &v);

    *off = 0;
    if (r)
        return r;
    for (ptr = v & 0xff, k = 0; ptr && k < 16; k++) {
        if ((r = obcm_cfg_read(cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)ptr, 1, &v)))
            return r;
        if (((v >> 8) & 0xff) == id) {
            *off = ptr;
            return 0;
        }
        ptr = v & 0xff;
    }
    return 0;
}

struct tmu_rd {
    int r;
    unsigned uc, dc;           /* adapter TMU cap offsets of the UFP / DFP, 0 = none */
    uint32_t rt[3];            /* router CS_0, CS_15, CS_18 */
    uint32_t tm[3];            /* router CS_1..3: local time */
    uint32_t up[3], dn[3];     /* the router's upstream adapter CS_6 / CS_8 / CS_9, the parent's DFP CS_6 / CS_8 / CS_9 */
};

static int tmu_adp3(struct obcm_cfg *cfg, uint64_t route, unsigned adp, unsigned cap, uint32_t *v)
{
    int r = obcm_cfg_read(cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)(cap + OBCM_TMU_ADP_CS_6), 1, &v[0]);

    if (!r)
        r = obcm_cfg_read(cfg, route, OBCM_SPACE_ADAPTER, (uint8_t)adp, (uint16_t)(cap + OBCM_TMU_ADP_CS_8), 2, &v[1]);
    return r;
}

static int tmu_read_one(struct obcm_enum *e, unsigned idx, struct tmu_rd *t)
{
    struct obcm_router *r = &e->rt[idx];

    memset(t, 0, sizeof *t);
    tbmon_w_drain();
    if (!r->tmu_cap)
        return t->r = 1;
    t->r = obcm_cfg_read(e->cfg, r->route, OBCM_SPACE_ROUTER, 0, (uint16_t)(r->tmu_cap + OBCM_TMU_RTR_CS_0), 1, &t->rt[0]);
    if (!t->r)
        t->r = obcm_cfg_read(e->cfg, r->route, OBCM_SPACE_ROUTER, 0, (uint16_t)(r->tmu_cap + OBCM_TMU_RTR_CS_1), 3, t->tm);
    if (!t->r)
        t->r = obcm_cfg_read(e->cfg, r->route, OBCM_SPACE_ROUTER, 0, (uint16_t)(r->tmu_cap + OBCM_TMU_RTR_CS_15), 1, &t->rt[1]);
    if (!t->r)
        t->r = obcm_cfg_read(e->cfg, r->route, OBCM_SPACE_ROUTER, 0, (uint16_t)(r->tmu_cap + OBCM_TMU_RTR_CS_18), 1, &t->rt[2]);
    if (t->r || r->is_host)
        return t->r;
    t->r = adp_cap(e->cfg, r->route, r->upstream, 3, &t->uc);
    if (!t->r && t->uc)
        t->r = tmu_adp3(e->cfg, r->route, r->upstream, t->uc, t->up);
    if (!t->r && r->parent < OBCM_ENUM_MAX_ROUTERS)
        t->r = adp_cap(e->cfg, e->rt[r->parent].route, r->parent_adapter, 3, &t->dc);
    if (!t->r && t->dc)
        t->r = tmu_adp3(e->cfg, e->rt[r->parent].route, r->parent_adapter, t->dc, t->dn);
    return t->r;
}

/* the fields obcm_policy_tmu_setup writes, checked by obcm_policy_tmu_check (CS_18 delta is information only) */
static unsigned tmu_diff(const struct tmu_rd *t)
{
    struct obcm_tmu_snap s;

    s.rtr_cs0 = t->rt[0];
    s.rtr_cs15 = t->rt[1];
    s.rtr_cs18 = t->rt[2];
    s.up_cs6 = t->up[0];
    s.up_cs8 = t->up[1];
    s.up_cs9 = t->up[2];
    s.dn_cs6 = t->dn[0];
    s.dn_cs8 = t->dn[1];
    s.dn_cs9 = t->dn[2];
    return obcm_policy_tmu_check(&s);
}

static unsigned tmu_dump(struct obcm_enum *e, unsigned *fails)
{
    unsigned i, n = 0;
    struct tmu_rd t;

    *fails = 0;
    for (i = 0; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS; i++) {
        struct obcm_router *r = &e->rt[i];
        uint32_t frac;
        uint64_t ns;

        if (!r->used)
            continue;
        n++;
        tmu_read_one(e, i, &t);
        if (t.r < 0)
            (*fails)++;
        ns = obcm_policy_tmu_time_ns(t.tm[0], t.tm[1], t.tm[2], &frac);
        if (r->is_host) {
            tw("TBMON tmu: r0 host cap 0x%x r=%d rtr cs0 %08x cs1-3 %08x %08x %08x time %lu.%09lu s cs15 %08x cs18 %08x", r->tmu_cap, t.r, t.rt[0], t.tm[0],
               t.tm[1], t.tm[2], (unsigned long)(ns / 1000000000ull), (unsigned long)(ns % 1000000000ull), t.rt[1], t.rt[2]);
            continue;
        }
        tw("TBMON tmu: r%lx depth %u cap 0x%x r=%d mode %u rtr cs0 %08x cs15 %08x cs18 %08x time %lu.%09lu s up a%u@%x cs6 %08x cs8 %08x cs9 %08x dfp a%u@%x cs6 %08x cs8 %08x "
           "cs9 %08x check 0x%x",
           (unsigned long)r->route, r->depth, r->tmu_cap, t.r, obcm_policy_tmu_current_mode(t.up[1]), t.rt[0], t.rt[1], t.rt[2],
           (unsigned long)(ns / 1000000000ull), (unsigned long)(ns % 1000000000ull), r->upstream, t.uc, t.up[0], t.up[1], t.up[2], r->parent_adapter, t.dc,
           t.dn[0], t.dn[1], t.dn[2], t.r ? 0 : tmu_diff(&t));
    }
    return n;
}

static const char *const tmu_post_name[] = {"none", "done", "skip-vendor", "skip-nohost", "skip-tspi", "timeout"};

static void cmd_tmu(unsigned port, const char *sub)
{
    struct obcm_enum *e = tbmon_w_enum(port);
    struct obcm_policy *p;
    unsigned n, fails, d, i, done = 0, bad = 0, info = 0;

    if (!e) {
        tfinal("TBV TMU FAIL stage=enum refused=E_PRECOND (tb enum %u first)", port);
        return;
    }
    while (*sub == ' ' || *sub == '\t')
        sub++;
    if (!strncmp(sub, "read", 4)) {
        n = tmu_dump(e, &fails);
        tfinal("TBV TMU READ %s routers=%u read_errors=%u host_cap=0x%x", fails ? "FAIL" : "PASS", n, fails, e->rt[0].tmu_cap);
        return;
    }
    if (strncmp(sub, "on", 2)) {
        tfinal("tb: usage: tb tmu 2 read|on");
        return;
    }
    p = obcm_policy_create(e, NULL);
    if (!p) {
        tfinal("TBV TMU ON FAIL stage=alloc");
        return;
    }
    for (d = 1; d < 8; d++)
        for (i = 1; i < e->nrt && i < OBCM_ENUM_MAX_ROUTERS; i++) {
            struct obcm_router *r = &e->rt[i];
            unsigned mode, m;
            int rc;
            struct tmu_rd t;

            if (!r->used || r->is_host || r->depth != d)
                continue;
            mode = obcm_policy_tmu_required_mode(p, i);
            tbmon_w_drain();
            rc = obcm_policy_tmu_setup(p, i);
            tw("TBMON tmu: r%lx depth %u mode %u setup rc=%d post %s ns 0x%lx (nocap %u unsup %u failed %u)", (unsigned long)r->route, d, mode, rc,
               tmu_post_name[p->tmu_post[i] < 6 ? p->tmu_post[i] : 0], (unsigned long)p->tmu_post_ns[i], p->tmu_nocap, p->tmu_unsup, p->tmu_failed);
            if (rc == OBCM_POL_ERR_UNSUP) {
                obcm_policy_destroy(p);
                tfinal("TBV TMU ON FAIL UNSUP r%lx mode %u (only enhanced uni is implemented)", (unsigned long)r->route, mode);
                return;
            }
            if (rc) {
                unsigned post = p->tmu_post[i] < 6 ? p->tmu_post[i] : 0;

                obcm_policy_destroy(p);
                (void)tmu_dump(e, &fails);
                tfinal("TBV TMU ON FAIL stage=setup r%lx rc=%d post=%s read_errors=%u", (unsigned long)r->route, rc, tmu_post_name[post], fails);
                return;
            }
            if (p->tmu_mode[i] != OBCM_TMU_MODE_ENH_UNI)
                continue; /* mode 0 or no capability: nothing written */
            done++;
            if (tmu_read_one(e, i, &t)) {
                bad++;
                tw("TBMON tmu: r%lx read-back r=%d", (unsigned long)r->route, t.r);
                continue;
            }
            m = tmu_diff(&t);
            if (m & ~OBCM_TMUCHK_INFO) {
                bad++;
                tw("TBMON tmu: r%lx read-back differs: check 0x%x", (unsigned long)r->route, m);
            }
            if (m & OBCM_TMUCHK_INFO)
                info++;
        }
    obcm_policy_destroy(p);
    n = tmu_dump(e, &fails);
    tfinal("TBV TMU ON %s routers_set=%u readback_bad=%u cs18_not_kept=%u routers=%u read_errors=%u host_cap=0x%x", bad || fails ? "FAIL" : "PASS", done, bad,
           info, n, fails, e->rt[0].tmu_cap);
}

/* ---- parse / dispatch ---- */

static int sp(char c)
{
    return c == ' ' || c == '\t';
}

static int word_is(const char *c, const char *w)
{
    size_t n = strlen(w);

    return !strncmp(c, w, n) && (sp(c[n]) || !c[n]);
}

int tbmon_dp_is_cmd(const char *text)
{
    while (sp(*text))
        text++;
    return word_is(text, "dpx") || word_is(text, "tmu");
}

static unsigned hexarg(const char *p)
{
    unsigned ok;

    while (sp(*p))
        p++;
    if (p[0] == '0' && p[1] == 'x')
        p += 2;
    return hexval(p, &ok);
}

int tbmon_dp_run(const char *text, char *out, size_t cap)
{
    const char *c = text;
    int tmu;
    unsigned port = 0;

    o_begin(out, cap);
    while (sp(*c))
        c++;
    tmu = word_is(c, "tmu");
    c += 3;
    while (sp(*c))
        c++;
    while (*c >= '0' && *c <= '9')
        port = port * 10 + (unsigned)(*c++ - '0');
    while (sp(*c))
        c++;
    if (!port_ok(port, tmu ? "TMU" : "DPX"))
        return 0;
    if (tmu) {
        cmd_tmu(port, c);
        return 0;
    }
    if (word_is(c, "state"))
        cmd_state(port);
    else if (word_is(c, "attach"))
        cmd_attach(port, hexarg(c + 6));
    else if (word_is(c, "link"))
        cmd_link(port, hexarg(c + 4));
    else if (word_is(c, "mode"))
        cmd_mode(port, c + 4);
    else if (word_is(c, "idle"))
        cmd_idle(c + 4);
    else {
        tfinal("tb: usage: tb dpx 2 state|attach [flags]|link [flags]|mode [WxH@HZ]|idle [0] | tb tmu 2 read|on");
        return -22;
    }
    return 0;
}
