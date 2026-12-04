/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See wlan_up.h. Every MMIO access is a guarded 32-bit one; a fault or an SError ends the command where it
 * happened, nothing is retried and nothing is switched off. The SMC traffic goes through the image's one SMC engine
 * (cpuperf_boot.c), so the fan controller and this client never hand out the same message id. */
#include "dbg/dbg_config.h"
#ifdef WLAN_UP
#include "wlan_up.h"
#include "adt.h"
#include "apcie_smc_gp13.h"
#include "soc/t6050/apcie_t6050_bringup.h"
#include "soc/t6050/apcie_t6050_params.h"
#include "apcie_tunables.h"
#include "exception.h"
#include "malloc.h"
#include "pmgr.h"
#include "smc.h"
#include "sideload_main.h"
#include "smc_engine.h"
#include "usbpt_dart.h"
#include "memory.h"
#include "ui_mtp.h"
#include "utils.h"
#include "vsprintf.h"
#include <stdarg.h>
#include <string.h>

#define ISR_A BIT(8)

struct smc_engine *cpuperf_smc_engine(u64 *win); /* cpuperf_boot.c */

/* ---- the text of every command of this boot ---- */

#define LOG_CAP 0x40000u
static char *g_log; /* heap: the image's .bss has no room for it */
static u32 g_len;

static void __attribute__((format(printf, 1, 2))) say(const char *fmt, ...)
{
    va_list ap;
    u32 left = LOG_CAP - g_len;
    int n;

    if (!g_log || left < 2)
        return;
    va_start(ap, fmt);
    n = vsnprintf(g_log + g_len, left, fmt, ap);
    va_end(ap);
    if (n > 0)
        g_len += (u32)n < left ? (u32)n : left - 1;
}

/* the reply: the lines added since `from`, the tail when they do not fit */
static void tail(u32 from, char *text, u32 cap)
{
    u32 n = g_len - from;

    if (n > cap - 1) {
        from = g_len - (cap - 1);
        while (from < g_len && g_log[from - 1] != '\n')
            from++;
        n = g_len - from;
    }
    memcpy(text, g_log + from, n);
    text[n] = 0;
}

/* ---- guarded MMIO (the pcipt_bringup.c pattern) ---- */

static bool g_stop; /* a fault or an SError: the command touches nothing more */

static int io_rd(void *ctx, u64 pa, u32 width, u64 *val, u64 *esr)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;
    u32 v;

    (void)ctx;
    if (width != 4) {
        *esr = 0;
        return 1;
    }
    exc_guard = GUARD_SKIP | GUARD_SILENT;
    v = read32(pa);
    sysop("dsb sy");
    sysop("isb");
    exc_guard = saved;
    if (exc_count != before) {
        *esr = in_el2() ? mrs(ESR_EL2) : mrs(ESR_EL1);
        return 1;
    }
    if (mrs(ISR_EL1) & ISR_A)
        return 2;
    *val = v;
    return 0;
}

static int io_wr32(void *ctx, u64 pa, u32 v, u64 *esr)
{
    enum exc_guard_t saved = exc_guard;
    int before = exc_count;

    (void)ctx;
    exc_guard = GUARD_SKIP | GUARD_SILENT;
    write32(pa, v);
    sysop("dsb sy");
    sysop("isb");
    exc_guard = saved;
    if (exc_count != before) {
        *esr = in_el2() ? mrs(ESR_EL2) : mrs(ESR_EL1);
        return 1;
    }
    return (mrs(ISR_EL1) & ISR_A) ? 2 : 0;
}

static u32 rd(u64 pa)
{
    u64 v = 0, esr = 0;
    int rc;

    if (g_stop)
        return 0;
    rc = io_rd(NULL, pa, 4, &v, &esr);
    if (rc) {
        say("wlan: read 0x%lx %s esr=0x%lx: stop\n", pa, rc == 2 ? "serror" : "fault", esr);
        g_stop = true;
        return 0;
    }
    return (u32)v;
}

static void wr(u64 pa, u32 v)
{
    u64 esr = 0;
    int rc;

    if (g_stop)
        return;
    rc = io_wr32(NULL, pa, v, &esr);
    if (rc) {
        say("wlan: write 0x%lx = 0x%08x %s esr=0x%lx: stop\n", pa, v, rc == 2 ? "serror" : "fault", esr);
        g_stop = true;
    }
}

/* read-modify-write with its line */
static void rmw(const char *what, u64 pa, u32 set, u32 clr)
{
    u32 old = rd(pa), nw = (old | set) & ~clr;

    if (g_stop)
        return;
    say("wlan: %s 0x%lx 0x%08x -> 0x%08x\n", what, pa, old, nw);
    wr(pa, nw);
}

/* poll until (word & mask) == want, bound_us; the line says how it ended */
static bool poll(const char *what, u64 pa, u32 mask, u32 want, u32 bound_us)
{
    u32 v = 0, us = 0;

    for (;;) {
        v = rd(pa);
        if (g_stop)
            return false;
        if ((v & mask) == want) {
            say("wlan: %s ok after %u us = 0x%08x\n", what, us, v);
            return true;
        }
        if (us >= bound_us)
            break;
        udelay(10);
        us += 10;
    }
    say("wlan: %s NOT reached after %u us = 0x%08x (mask 0x%x want 0x%x)\n", what, bound_us, v, mask, want);
    return false;
}

/* ---- the engine's seams ---- */

static u32 io_now_ms(void *ctx)
{
    (void)ctx;
    return (u32)ticks_to_msecs(get_ticks());
}

static void io_delay_ms(void *ctx, u32 ms)
{
    (void)ctx;
    mdelay(ms);
}

static void io_udelay(void *ctx, u32 us)
{
    (void)ctx;
    udelay(us);
}

static int io_ps_info(void *ctx, u16 id, u64 *ps_addr, u8 *flags, u16 parents[4])
{
    (void)ctx;
    return pmgr_ps_info_id(0, id, ps_addr, flags, parents);
}

static int node_reg(const char *node, u32 index, u64 *base, u64 *len)
{
    int path[8];

    if (adt_path_offset_trace(adt, node, path) < 0)
        return -1;
    return adt_get_reg(adt, path, "reg", (int)index, base, len);
}

static int io_reg_info(void *ctx, u32 index, u64 *base, u64 *len)
{
    (void)ctx;
    return node_reg(APCIE_NODE_RC, index, base, len);
}

static int io_gpio_reg_info(void *ctx, u32 index, u64 *base, u64 *len)
{
    (void)ctx;
    return node_reg(APCIE_NODE_GPIO0, index, base, len);
}

/* ---- the SMC seam over the image's engine: the client's message id is swapped for the engine's ---- */

u64 smc_msg_read_key(u32 id, u32 key, u32 size)
{
    return 0x10 | ((u64)(id & 15) << 12) | ((u64)(size & 0xFF) << 16) | ((u64)key << 32);
}

/* the RW_KEY form of the 2M query client: linked, never sent (the engine refuses opcode 0x20) */
u64 smc_msg_rw_key(u32 id, u32 key, u32 wsize, u32 size)
{
    return 0x20 | ((u64)(id & 15) << 12) | ((u64)(size & 0xFF) << 16) | ((u64)(wsize & 0xFF) << 24) | ((u64)key << 32);
}

static struct {
    struct smc_engine *e;
    u64 win;
    s8 eid; /* the engine id in flight, -1 none */
    u8 cid; /* the client's id of that message */
} g_smc = {.eid = -1};

static int smc_send_cb(void *ctx, u64 msg)
{
    u64 t0 = get_ticks();
    u8 id = 0;
    int rc;

    (void)ctx;
    if (!g_smc.e || g_smc.eid >= 0)
        return -1;
    do {
        rc = smc_eng_submit(g_smc.e, msg & ~(0xfULL << 12), &id);
        if (rc == SMC_ENG_EBUSY)
            smc_eng_pump(g_smc.e);
    } while (rc == SMC_ENG_EBUSY && ticks_to_msecs(get_ticks() - t0) < 200);
    if (rc) {
        say("wlan: smc submit op 0x%02x rc=%d\n", (u32)(msg & 0xff), rc);
        return -1;
    }
    g_smc.eid = (s8)id;
    g_smc.cid = (u8)((msg >> 12) & 15);
    return 0;
}

static int smc_pop_cb(void *ctx, u32 *ep, u64 *msg)
{
    u64 reply = 0;
    int rc;

    (void)ctx;
    if (!g_smc.e || g_smc.eid < 0)
        return 0;
    smc_eng_pump(g_smc.e);
    rc = smc_eng_poll(g_smc.e, (u8)g_smc.eid, &reply);
    if (rc == 0)
        return 0;
    g_smc.eid = -1;
    if (rc != 1 && !(rc == SMC_ENG_EIO && (reply & 0xff))) {
        say("wlan: smc poll rc=%d\n", rc);
        return -1;
    }
    say("wlan: smc reply 0x%016lx\n", reply);
    *ep = 0x20;
    *msg = (reply & ~(0xfULL << 12)) | ((u64)g_smc.cid << 12);
    return 1;
}

static u32 smc_key_info_size_cb(void *ctx)
{
    (void)ctx;
    return read8(g_smc.win);
}

static u8 smc_claim_cb(void *ctx, struct apcie_smc_snap *out)
{
    (void)ctx;
    if (!g_smc.e)
        return APCIE_SMC_CLAIM_REFUSED;
    *out = (struct apcie_smc_snap){.afe = APCIE_SMC_AFE_DONE, .claimed = 1, .next_id = 0, .win = g_smc.win};
    return APCIE_SMC_CLAIMED;
}

static int smc_win_wr32_cb(void *ctx, u64 win, u32 val)
{
    (void)ctx;
    write32(win, val);
    sysop("dsb sy");
    return 0;
}

/* the engine's own 20 ms request timeout is the fan controller's; this client's operations get 1 s */
static bool smc_long_timeout(bool on)
{
    u64 t0 = get_ticks();

    while (!smc_eng_set_timeout(g_smc.e, on ? 1000000u : 0)) {
        smc_eng_pump(g_smc.e);
        if (ticks_to_msecs(get_ticks() - t0) > 300)
            return false;
    }
    return true;
}

/* ---- wlan up ---- */

static struct apcie_t6050_params g_p;
static bool g_p_ok;
static u64 g_port, g_glue, g_gpio, g_ecam;
static u32 g_pin;
static u8 g_pwr, g_link;

static bool windows(void)
{
    struct apcie_prop_ops props;
    u64 len = 0;
    int rc;

    if (g_p_ok)
        return true;
    apcie_t6050_params_ops_adt(&props, adt);
    rc = apcie_t6050_params_read(&props, &g_p);
    if (rc) {
        say("wlan: adt params error %d\n", rc);
        return false;
    }
    if (io_reg_info(NULL, 0, &g_ecam, &len) || io_reg_info(NULL, 16, &g_port, &len) || io_reg_info(NULL, 18, &g_glue, &len) ||
        io_gpio_reg_info(NULL, 0, &g_gpio, &len) || !g_ecam || !g_port || !g_glue || !g_gpio) {
        say("wlan: a reg window is missing\n");
        return false;
    }
    if (!g_p.fn_perst.present || g_p.fn_perst.w[1] != APCIE_TAG_GPIO) {
        say("wlan: function-perst is not a GPIO record\n");
        return false;
    }
    g_pin = g_p.fn_perst.w[2];
    say("wlan: windows ecam=0x%lx port=0x%lx glue=0x%lx gpio0=0x%lx perst pin %u, max speed %u, t-refclk-to-perst %u us\n", g_ecam,
        g_port, g_glue, g_gpio, g_pin, g_p.max_link_speed, g_p.t_refclk_to_perst_us);
    g_p_ok = true;
    return true;
}

static void cmd_up(u32 stage_max)
{
    char *buf = malloc(APCIE_BRINGUP_MIN_CAP + 4096);
    static bool ran;
    struct apcie_smc_io smc = {.send = smc_send_cb, .pop = smc_pop_cb, .key_info_size = smc_key_info_size_cb, .claim = smc_claim_cb,
                               .win_wr32 = smc_win_wr32_cb};
    struct apcie_prop_ops props;
    struct apcie_bringup_io io;
    struct apcie_bringup_res res;

    if (ran || !buf) {
        say("wlan: up already ran in this boot (or no memory), nothing done\n");
        free(buf);
        return;
    }
    ran = true;
    g_smc.e = cpuperf_smc_engine(&g_smc.win);
    if (!g_smc.e || g_smc.e->dead || !g_smc.win) {
        say("wlan: no live SMC engine (the session did not open), nothing done\n");
        free(buf);
        return;
    }
    smc_eng_allow_op(g_smc.e, 0x11); /* WRITE_KEY: the same one opcode the fan controller opts in */
    if (!smc_long_timeout(true)) {
        say("wlan: the SMC engine has requests in flight that do not end, nothing done\n");
        free(buf);
        return;
    }
    apcie_t6050_params_ops_adt(&props, adt);
    io = (struct apcie_bringup_io){.smc = &smc,
                                   .now_ms = io_now_ms,
                                   .delay_ms = io_delay_ms,
                                   .rd = io_rd,
                                   .wr32 = io_wr32,
                                   .udelay = io_udelay,
                                   .ps_info = io_ps_info,
                                   .reg_info = io_reg_info,
                                   .gpio_reg_info = io_gpio_reg_info,
                                   .props = &props};
    if (stage_max > 3)
        stage_max = 3;
    apcie_bringup_run(&io, stage_max, buf, APCIE_BRINGUP_MIN_CAP + 4096, &res);
    (void)smc_long_timeout(false);
    say("%s", buf);
    free(buf);
    g_pwr = res.pwr;
    say("wlan: up status %d at stage %u, ps writes %u, pwr %u\n", res.status, res.stage, res.writes, res.pwr);
}

/* ---- wlan port ---- */

struct tun_ctx {
    u64 base;
};

static u32 tun_rd(void *ctx, u32 off)
{
    return rd(((struct tun_ctx *)ctx)->base + off);
}

static void tun_wr(void *ctx, u32 off, u32 val)
{
    say("wlan:   tunable 0x%lx = 0x%08x\n", ((struct tun_ctx *)ctx)->base + off, val);
    wr(((struct tun_ctx *)ctx)->base + off, val);
}

static void tunables(const char *prop, u64 base, u32 window)
{
    struct tun_ctx c = {base};
    struct apcie_tun_ops ops = {.rd32 = tun_rd, .wr32 = tun_wr, .ctx = &c};
    struct apcie_tun_result r = {0};
    u32 len = 0;
    int node = adt_path_offset(adt, "/arm-io/apcie0/pci-bridge0");
    const void *blob = node < 0 ? NULL : adt_getprop(adt, node, prop, &len);
    int rc;

    if (g_stop)
        return;
    if (!blob) {
        say("wlan: %s absent\n", prop);
        return;
    }
    rc = apcie_tun_apply(blob, len, window, &ops, &r);
    say("wlan: %s rc=%d records %u matched %u written %u\n", prop, rc, r.records, r.matched, r.written);
}

/* the PCI Express capability of the root port (bus 0), 0 when none */
static u32 rp_pcie_cap(void)
{
    u32 p = rd(g_ecam + 0x34) & 0xfc;

    for (u32 i = 0; i < 48 && p && !g_stop; i++) {
        u32 w = rd(g_ecam + p);

        if ((w & 0xff) == 0x10)
            return p;
        p = (w >> 8) & 0xfc;
    }
    return 0;
}

static void cmd_port(u32 link_ms, bool again)
{
    static const struct {
        u16 off;
        u32 val;
    } rows_a[] = {{0x088, 0x110}, {0x100, 0xffffffff}, {0x148, 0xffffffff}, {0x210, 0xffffffff}, {0x080, 0},          {0x084, 0},
                  {0x104, 0xfffffff0}, {0x124, 0x100}, {0x16c, 0},          {0x13c, 0},          {0x800, 0x00100100}, {0x808, 0x001001ff},
                  {0x82c, 0x00010000}},
      rows_b[] = {{0x130, 0x03020000}, {0x140, 0x10}, {0x144, 0x00253770}, {0x21c, 0}, {0x834, 0}, {0x83c, 0}};
    static bool ran;
    u64 P, G, E, pinw;
    u32 cap, v;

    if (ran && !again) {
        say("wlan: port already ran in this boot, nothing done\n");
        return;
    }
    if (!windows())
        return;
    if (again && !ran) {
        say("wlan: reenum: the port was never brought up, nothing done\n");
        return;
    }
    if (!g_pwr) {
        say("wlan: module power is not on (`wlan up 3` first), nothing done\n");
        return;
    }
    ran = true;
    P = g_port;
    G = g_glue;
    E = g_ecam;
    pinw = g_gpio + (u64)g_pin * 4;
    if (again) {
        /* the re-enumeration the host owes the module at exec stage 4 (CentauriControl::ExecStageChanged -> TriggerReenumeration): the
         * port goes down (LTSSM off, endpoint PERST# low; macOS: 3.7 ms) and is enabled again by the same sequence as the first time */
        /* AppleEmbeddedPCIEPort::disableRootPort (EPCIE 0x33580): PME_Turn_Off (requestPMEToBroadcast: port +0x88 = 0x11), the ack
         * (+0x88 bit 0 clear, 10 ms), L2 entry (+0x208 bit 6), then the endpoint reset and the port hardware off. Run wlan2-e1 without
         * the handshake (LTSSM off and PERST# at once): the link did not come back within 1 s. */
        say("wlan: reenum: port 0x88=0x%08x before\n", rd(P + 0x88));
        wr(P + 0x88, 0x11);
        (void)poll("pme_to ack (0x88 bit0 clear)", P + 0x88, 1, 0, 20000);
        (void)poll("l2 entry (0x208 bit6)", P + 0x208, 0x40, 0x40, 50000);
        rmw("endpoint perst# pin low", pinw, 0, 1);
        rmw("ltssm stop", P + 0x80, 0, 1);
        mdelay(5);
        say("wlan: reenum: port down, linksts 0x%08x\n", rd(P + 0x208));
        g_link = 0;
        if (g_stop)
            return;
    }

    /* 1. _resetPortHardware (PCIE 0x1b068): 21 full-value stores, no read */
    for (u32 i = 0; i < sizeof rows_a / sizeof rows_a[0]; i++)
        wr(P + rows_a[i].off, rows_a[i].val);
    for (u32 i = 0; i < 64; i++)
        wr(P + 0x3000 + 4 * i, 0);
    for (u32 i = 0; i < 256; i++)
        wr(P + 0x3800 + 4 * i, 0);
    for (u32 i = 0; i < sizeof rows_b / sizeof rows_b[0]; i++)
        wr(P + rows_b[i].off, rows_b[i].val);
    if (g_stop)
        return;
    say("wlan: port reset rows written\n");

    /* 2..8. enablePortHardware (PCIE 0x1aa60) */
    tunables("apcie-config-tunables", P, 0x8000);
    rmw("port enable", P + 0x800, 1, 0);
    say("wlan: pipe reset status 0xa8=0x%08x\n", rd(P + 0xa8));
    mdelay(1);
    say("wlan: pipe reset status 0xa8=0x%08x after 1 ms\n", rd(P + 0xa8));
    rmw("root port perst release", P + 0x82c, 1, 0);
    mdelay(1);
    say("wlan: pipe reset status 0xa8=0x%08x 1 ms after the release\n", rd(P + 0xa8));
    rmw("ret pipe reset en clear", P + 0x82c, 0, 0x10000);
    if (!poll("port ready 0x804 bit0", P + 0x804, 1, 1, 250000))
        goto out;
    rmw("appclk auto dis off", P + 0x800, 0, 0x100);

    /* 9. _initializeRootComplex (PCIE 0x1b7fc): the bridge config is the root port's configuration space */
    (void)poll("linksts busy clear", P + 0x208, 4, 0, 50000);
    v = rd(E);
    say("wlan: root port id=0x%08x class=0x%08x\n", v, rd(E + 8));
    if (g_stop || v == 0xffffffff || v == 0) {
        say("wlan: root port configuration space does not answer\n");
        goto out;
    }
    cap = rp_pcie_cap();
    say("wlan: root port pcie cap at 0x%x lnkcap=0x%08x lnkctl/sta=0x%08x lnkctl2=0x%08x\n", cap, cap ? rd(E + cap + 0xc) : 0,
        cap ? rd(E + cap + 0x10) : 0, cap ? rd(E + cap + 0x30) : 0);
    rmw("rc 0x8bc bit0 set", E + 0x8bc, 1, 0);
    tunables("pcie-rc-tunables", E, 0x1000);
    rmw("rc 0x890 shadow gen3", E + 0x890, 0, 0x03000000);
    tunables("pcie-rc-gen3-shadow-tunables", E, 0x1000);
    rmw("rc 0x890 shadow gen4", E + 0x890, 0x01000000, 0x02000000);
    tunables("pcie-rc-gen4-shadow-tunables", E, 0x1000);
    rmw("rc 0x890 shadow clear", E + 0x890, 0, 0x03000000);
    tunables("pcie-rc-gen5-shadow-tunables", E, 0x1000);
    rmw("rc 0x194 bit0 set", E + 0x194, 1, 0);
    if (cap && g_p.max_link_speed >= 1 && g_p.max_link_speed <= 5) {
        u32 l2 = rd(E + cap + 0x30);

        say("wlan: rc target link speed 0x%lx 0x%08x -> speed %u\n", E + cap + 0x30, l2, g_p.max_link_speed);
        wr(E + cap + 0x30, (l2 & 0x0000fff0) | g_p.max_link_speed); /* LNKSTA2's W1C bits are written 0 */
    }
    rmw("rc 0x8bc bit0 toggle", E + 0x8bc, 0, 1);
    rmw("rc 0x80 bit10 set", E + 0x80, 0x400, 0);
    if (g_p.max_link_speed >= 2)
        rmw("rc 0x80c bit17 set", E + 0x80c, 0x20000, 0);
    if (g_stop)
        return;

    /* 10. enableLinkTraining (EPCIE 0x2c36c): the refclk buffer, t-refclk-to-perst, the endpoint PERST# pin, LTSSM */
    rmw("refclk0 req", G, 1, 0);
    if (!poll("refclk0 ack", G, 4, 4, 50000))
        goto out;
    rmw("refclk1 req", G, 2, 0);
    if (!poll("refclk1 ack", G, 8, 8, 50000))
        goto out;
    rmw("refclk bit4 clear", G, 0, 0x10);
    udelay(1);
    rmw("refclk en bit9", G, 0x200, 0);
    rmw("refclk en bit10", G, 0x400, 0);
    udelay(g_p.t_refclk_to_perst_us ? g_p.t_refclk_to_perst_us : 100);
    rmw("endpoint perst# pin high", pinw, 1, 0);
    rmw("ltssm start", P + 0x80, 1, 0);
    if (g_stop)
        return;
    {
        u32 ms = 0;

        for (;;) {
            v = rd(P + 0x208);
            if (g_stop || (v & 1) || ms >= link_ms)
                break;
            mdelay(1);
            ms++;
        }
        g_link = !g_stop && (v & 1);
        say("wlan: link %s after %u ms: linksts 0x208=0x%08x\n", g_link ? "UP" : "down", ms, v);
    }
out:
    if (!g_stop && rd(g_ecam) != 0xffffffff) {
        cap = rp_pcie_cap();
        if (cap)
            say("wlan: root port lnkctl/sta=0x%08x lnkctl2/sta2=0x%08x\n", rd(E + cap + 0x10), rd(E + cap + 0x30));
    }
    say("wlan: port result: pwr on link %s\n", g_link ? "up" : "down");
}

/* ---- wlan cfg ---- */

static void cmd_cfg(void)
{
    u64 E, D;
    u32 v;

    if (!windows())
        return;
    E = g_ecam;
    v = rd(E + 0x18);
    say("wlan: root port id=0x%08x cmd/sts=0x%08x class=0x%08x buses=0x%08x linksts=0x%08x\n", rd(E), rd(E + 4), rd(E + 8), v,
        rd(g_port + 0x208));
    if (g_stop)
        return;
    if (!(rd(g_port + 0x208) & 1)) {
        say("wlan: the link is down, the endpoint is not read\n");
        return;
    }
    if (((v >> 8) & 0xff) == 0) {
        wr(E + 0x18, (v & 0xff000000) | 0x00010100);
        say("wlan: root port buses := primary 0 secondary 1 subordinate 1, reads back 0x%08x\n", rd(E + 0x18));
    }
    D = E + ((u64)((rd(E + 0x18) >> 8) & 0xff) << 20);
    for (u32 fn = 0; fn < 8 && !g_stop; fn++) {
        u64 F = D + ((u64)fn << 12);
        u32 id = rd(F);

        if (g_stop)
            return;
        if (id == 0xffffffff || id == 0) {
            say("wlan: 01:00.%u id=0x%08x (absent)\n", fn, id);
            if (fn == 0)
                return;
            continue;
        }
        say("wlan: 01:00.%u vendor=0x%04x device=0x%04x cmd/sts=0x%08x class/rev=0x%08x hdr=0x%08x subsys=0x%08x\n", fn, id & 0xffff,
            id >> 16, rd(F + 4), rd(F + 8), rd(F + 0xc), rd(F + 0x2c));
        say("wlan: 01:00.%u bars %08x %08x %08x %08x %08x %08x irq=0x%08x\n", fn, rd(F + 0x10), rd(F + 0x14), rd(F + 0x18), rd(F + 0x1c),
            rd(F + 0x20), rd(F + 0x24), rd(F + 0x3c));
        if (fn == 0 && !(rd(F + 0xc) & 0x00800000))
            break; /* not multi-function */
    }
}

/* ---- wlan rom ---- */

/* The module's functions sit in apcie0's 32-bit memory range: PCI 0x80000000 = CPU 0xb80000000 (the ADT `ranges` of apcie0); macOS puts
 * the control function's BAR0 (64 KiB) at PCI 0x84020000 and its BAR4 (32 MiB) at 0x82000000 (recon-chip-adt row 28). */
#define WL_PCI_TO_CPU 0xb00000000ull
#define WL_BAR0_PCI   0x84020000u
#define WL_BAR4_PCI   0x82000000u

/* steps: 1 the root port's window, 2 + the endpoint's BARs and memory decode, 3 + one read of exec_stage, 4 + every ROM-stage register */
static void cmd_rom(u32 steps)
{
    u64 E, F, B;
    u32 bus, id, b0, b4, sz0, sz4;

    if (!windows())
        return;
    E = g_ecam;
    if (!(rd(g_port + 0x208) & 1)) {
        say("wlan: the link is down, nothing done\n");
        return;
    }
    bus = (rd(E + 0x18) >> 8) & 0xff;
    if (!bus) {
        say("wlan: the root port has no secondary bus (`wlan cfg` first), nothing done\n");
        return;
    }
    F = E + ((u64)bus << 20);
    id = rd(F);
    if (g_stop || (id & 0xffff) != 0x106b) {
        say("wlan: %02x:00.0 id=0x%08x is not an Apple device, nothing done\n", bus, id);
        return;
    }
    /* 1. the root port forwards PCI 0x82000000..0x84ffffff, no prefetchable window; memory decode and bus master on */
    wr(E + 0x20, 0x84f08200);
    wr(E + 0x24, 0x0000fff0);
    wr(E + 0x04, (rd(E + 0x04) & 0xffff) | 0x6);
    say("wlan: root port mem window 0x20=0x%08x 0x24=0x%08x cmd/sts=0x%08x\n", rd(E + 0x20), rd(E + 0x24), rd(E + 0x04));
    if (g_stop || steps < 2)
        return;
    /* 2. size and place the two BARs with memory decode off, then decode on */
    wr(F + 0x04, rd(F + 0x04) & 0xfff8);
    b0 = rd(F + 0x10);
    wr(F + 0x10, 0xffffffff);
    sz0 = rd(F + 0x10);
    b4 = rd(F + 0x20);
    wr(F + 0x20, 0xffffffff);
    sz4 = rd(F + 0x20);
    say("wlan: bar0 was 0x%08x sizes as 0x%08x (%u bytes), bar4 was 0x%08x sizes as 0x%08x (%u bytes)\n", b0, sz0, ~(sz0 & ~0xfu) + 1, b4,
        sz4, ~(sz4 & ~0xfu) + 1);
    wr(F + 0x10, WL_BAR0_PCI);
    wr(F + 0x14, 0);
    wr(F + 0x20, WL_BAR4_PCI);
    wr(F + 0x24, 0);
    wr(F + 0x04, (rd(F + 0x04) & 0xffff) | 0x2);
    say("wlan: %02x:00.0 bar0=0x%08x:%08x bar4=0x%08x:%08x cmd/sts=0x%08x cfg 0xf80=0x%08x\n", bus, rd(F + 0x14), rd(F + 0x10), rd(F + 0x24),
        rd(F + 0x20), rd(F + 0x04), rd(F + 0xf80));
    if (g_stop || steps < 3)
        return;
    /* 3. the first access through the memory window */
    B = WL_PCI_TO_CPU + WL_BAR0_PCI;
    say("wlan: rom bar0+0x8000 exec_stage = 0x%08x\n", rd(B + 0x8000));
    /* steps 4..: the ROM-stage register list, removed for image room (in 110c8410); an unimplemented register hangs the fabric */
}

/* ---- wlan boot / wlan stat ---- */

#define WL_IOVA 0x40000000ull /* where the sideload window appears to the module: below 4 GiB and outside the root port's memory window (PCI 0x82000000..0x84ffffff), or the bridge refuses the module's requests (run wlan2-e4: received master abort) */
#define WL_SEC_OFF 0x2000000ull /* the secondary (memswap) memory inside the window */
#define WL_SID 1u /* the stream the boot ROM function is given: slot 1 of the port's RID2SID table, stream 1 of dart-apcie0 */

static u64 g_dart; /* dart-apcie0 reg[0] */
static u64 g_msi_pa; /* the page the endpoint's MSI is written to */
static u64 g_sec_pa; /* the secondary ftab memory */
static u32 g_sec_len;

static u32 dart_rd(void *ctx, u32 off)
{
    (void)ctx;
    return rd(g_dart + off);
}

static void dart_wr(void *ctx, u32 off, u32 val)
{
    (void)ctx;
    wr(g_dart + off, val);
}

static bool link_up(void)
{
    return !g_stop && (rd(g_port + 0x208) & 1);
}

/* the extended capability `id` of the function at configuration base F, 0 when none */
static u32 ext_cap(u64 F, u32 id)
{
    u32 p = 0x100;

    for (u32 i = 0; i < 64 && p >= 0x100 && !g_stop; i++) {
        u32 w = rd(F + p);

        if (w == 0 || w == 0xffffffff)
            return 0;
        if ((w & 0xffff) == id)
            return p;
        p = (w >> 20) & 0xffc;
    }
    return 0;
}

/* host RAM as 32-bit words, 16 bytes a line, the address relative to base */
static void dump(u64 base, u64 a, u32 len)
{
    for (u32 i = 0; i < len; i += 16)
        say("wlan: %lx: %08x %08x %08x %08x\n", a + i - base, read32(a + i), read32(a + i + 4), read32(a + i + 8), read32(a + i + 12));
}

/* `wlan stat <off> [len]`: host RAM only, the sideload window at <off>: the non-zero words of the range and 0x40 bytes at its start
 * and at its first non-zero word. What the module wrote (secondary memory, working copy, rings) is read here, never through BAR0. */
static void cmd_stat(u64 off, u64 len)
{
    u64 win = 0, ws = 0, i, first = ~0ull, last = 0, a;
    u32 nz = 0;

    sideload_window_get(&win, &ws);
    if (!len)
        len = 0x40;
    if (!win || (off & 3) || off + len > ws - 0x4000)
        return;
    a = win + off;
    dc_civac_range((void *)a, len);
    for (i = 0; i < len; i += 4)
        if (read32(a + i)) {
            nz++;
            last = i;
            if (first == ~0ull)
                first = i;
        }
    say("wlan: mem +0x%lx len 0x%lx: %u non-zero words, first +0x%lx last +0x%lx\n", off, len, nz, first, last);
    dump(win, a, 0x40);
    if (nz && first >= 0x40)
        dump(win, a + (first & ~15ull), 0x40);
}

static void ptm_enable(void)
{
    u64 F = g_ecam + 0x100000;
    u32 r = ext_cap(g_ecam, 0x1f), e = ext_cap(F, 0x1f);

    say("wlan: ptm cap root 0x%x endpoint 0x%x\n", r, e);
    if (r) {
        /* APCIECoreRCGen4Port::enablePortPTM(true) (PCIE 0x1dfb0): port +0x2b0 = 1; per speed index 0..4 the selector (bridge config
         * 0x328 low nibble) and the two 12-bit latencies of AppleT6050PCIePort::_getLatency (table at slice 0x5698, the one for the
         * narrow ports; which table port 0 takes is an inference); then the PTM control enable bit */
        static const u16 lat[5][2] = {{0x9c, 0x251}, {0x4d, 0x128}, {0x77, 0x112}, {0x3c, 0x8a}, {0x1e, 0x44}};
        u32 cap = rd(g_ecam + r + 4), old = rd(g_ecam + r + 8);

        wr(g_port + 0x2b0, 1);
        for (u32 i = 0; i < 5 && !g_stop; i++) {
            wr(g_ecam + 0x328, (rd(g_ecam + 0x328) & ~0xfu) | i);
            wr(g_ecam + 0x318, (rd(g_ecam + 0x318) & ~0xfffu) | lat[i][0]);
            wr(g_ecam + 0x31c, (rd(g_ecam + 0x31c) & ~0xfffu) | lat[i][1]);
        }
        say("wlan: port 0x2b0=0x%08x bridge 0x318=0x%08x 0x31c=0x%08x 0x328=0x%08x\n", rd(g_port + 0x2b0), rd(g_ecam + 0x318), rd(g_ecam + 0x31c),
            rd(g_ecam + 0x328));
        wr(g_ecam + r + 8, old | 3); /* enable and root select: the root port is the time source */
        say("wlan: root ptm cap=0x%08x ctrl 0x%08x -> 0x%08x\n", cap, old, rd(g_ecam + r + 8));
    }
    if (e) {
        u32 cap = rd(F + e + 4), old = rd(F + e + 8);

        wr(F + e + 8, old | 1);
        say("wlan: endpoint ptm cap=0x%08x ctrl 0x%08x -> 0x%08x\n", cap, old, rd(F + e + 8));
    }
}

static void memswap_fn(u64 F, u64 win, u32 fn);

static void cmd_boot(u64 len, bool late)
{
    static u8 sent; /* bit per exec stage an image went out in */
    u32 npg, nl2, stage, db;
    u64 tbytes, msi_pa;
    u64 B = WL_PCI_TO_CPU + WL_BAR0_PCI, F, win = 0, wsize = 0, dlen = 0, tbl_pa, plen = (len + 0xfff) & ~0xfffull;
    void *tbuf;
    u32 v, ms;
    int rc;

    if (!windows() || !link_up()) {
        say("wlan: boot: no link, nothing done\n");
        return;
    }
    F = g_ecam + 0x100000;
    if (rd(F + 0x10) != (WL_BAR0_PCI | 0xc)) {
        say("wlan: boot: bar0 is not placed (`wlan rom 2` first), nothing done\n");
        return;
    }
    sideload_window_get(&win, &wsize);
    if (!win || len < 0x1000 || plen + 0xc000 > wsize) {
        say("wlan: boot: no sideload window for 0x%lx bytes (window 0x%lx+0x%lx), nothing done\n", len, win, wsize);
        return;
    }
    {
        const u32 *h = (const u32 *)win;

        if (h[8] != 0x736f6b72 || h[9] != 0x62617466 || !h[4] || !h[5] || (u64)h[4] + h[5] > len) {
            say("wlan: boot: the window does not hold an ftab with a manifest (magic 0x%08x 0x%08x manifest off 0x%x len 0x%x), nothing done\n",
                h[8], h[9], h[4], h[5]);
            return;
        }
        say("wlan: boot: ftab at 0x%lx len 0x%lx (padded 0x%lx), %u entries, manifest at 0x%x len 0x%x\n", win, len, plen, h[10], h[4], h[5]);
    }
    if (node_reg("/arm-io/dart-apcie0", 0, &g_dart, &dlen) || !g_dart) {
        say("wlan: boot: no dart-apcie0 reg, nothing done\n");
        return;
    }
    if (sent) {
        /* a later stage (after `wlan reenum`): the port's tables and the endpoint's configuration are new, and the module announces its
         * stage by MSI, so stream, bus master, MSI and PTM come first, then the stage is read */
        u32 bus = (rd(g_ecam + 0x18) >> 8) & 0xff;

        wr(g_port + 0x3000 + 4 * WL_SID, 0x80000000 | (WL_SID << 16) | (bus << 8));
        wr(F + 0x04, (rd(F + 0x04) & 0xffff) | 0x6);
        wr(F + 0x54, (u32)(WL_IOVA + plen + 0x4000));
        wr(F + 0x58, 0);
        wr(F + 0x5c, 0x4d52);
        wr(F + 0x50, rd(F + 0x50) | 0x00010000);
        ptm_enable();
        say("wlan: boot: endpoint set up again: rid2sid 0x%08x cmd/sts 0x%08x msi 0x%08x\n", rd(g_port + 0x3000 + 4 * WL_SID), rd(F + 0x04),
            rd(F + 0x50));
        if (g_stop)
            return;
    }
    printf("wlan: mark: exec_stage read\n");
    mdelay(15);
    stage = rd(B + 0x8000);
    for (ms = 0; sent && stage == 4 && ms < 3000 && link_up(); ms += 20) {
        mdelay(20);
        stage = rd(B + 0x8000);
    }
    if (g_stop || (stage != 0 && stage != 1) || (sent & (1u << stage))) {
        say("wlan: boot: exec_stage 0x%08x: no image is sent in this stage (sent mask 0x%x)\n", stage, sent);
        return;
    }
    say("wlan: boot: exec_stage %u\n", stage);
    sent |= 1u << stage;
    db = stage == 0 ? 0x9000 : 0x9070; /* image_doorbell of the rom / boot stage (AirshipDK t2026-CentauriControl.plist) */
    if (stage != 0) {
        /* memswap before the second image (CentauriTransport::createSecondaryFtab, CentauriControl::AllocateSecondaryMemory):
         * a host buffer as large as the secondary ftab the `2ftb` entry describes, that header copied to its start, the rest zero;
         * its device address and length go into the control function's configuration space, 0xf88/0xf8c/0xf90
         * (CentauriSubsystem::ConfigureEndpointForMemSwap). The buffer is the window's second half. */
        const u32 *h = (const u32 *)win;
        const u8 *sec = NULL;
        u32 seclen = 0, ext = 0;
        u64 mem = win + WL_SEC_OFF;

        for (u32 i = 0; i < h[10] && i < 256; i++)
            if (h[12 + 4 * i] == 0x62746632) { /* '2ftb' */
                sec = (const u8 *)win + h[13 + 4 * i];
                seclen = h[14 + 4 * i];
            }
        if (!sec || seclen < 0x40 || seclen > 0x4000) {
            say("wlan: boot: no 2ftb entry in the ftab, stop\n");
            return;
        }
        {
            const u32 *sh = (const u32 *)sec;

            for (u32 i = 0; i < sh[10] && 0x30 + 16 * (i + 1) <= seclen; i++)
                if (sh[13 + 4 * i] + sh[14 + 4 * i] > ext)
                    ext = sh[13 + 4 * i] + sh[14 + 4 * i];
        }
        if (!ext || WL_SEC_OFF + (u64)ext + 0x4000 > wsize || plen + 0xc000 > WL_SEC_OFF) {
            say("wlan: boot: the secondary ftab (0x%x bytes) does not fit the window, stop\n", ext);
            return;
        }
        memset((void *)mem, 0, (ext + 0x3fff) & ~0x3fffu);
        memcpy((void *)mem, sec, seclen);
        dc_cvac_range((void *)mem, (ext + 0x3fff) & ~0x3fffu);
        wr(F + 0xf88, (u32)(WL_IOVA + WL_SEC_OFF));
        wr(F + 0xf8c, 0);
        wr(F + 0xf90, ext);
        g_sec_pa = mem;
        g_sec_len = seclen;
        say("wlan: memswap: secondary ftab header %u bytes, %u entries, extent 0x%x at pa 0x%lx iova 0x%lx; cfg 0xf88=0x%08x 0xf8c=0x%08x 0xf90=0x%08x\n",
            seclen, ((const u32 *)sec)[10], ext, mem, (u64)(WL_IOVA + WL_SEC_OFF), rd(F + 0xf88), rd(F + 0xf8c), rd(F + 0xf90));
        if (g_stop)
            return;
        goto send;
    }

    /* 1. the identity table over the sideload window (IOVA == PA) on stream WL_SID */
    printf("wlan: mark: dart reads at 0x%lx\n", g_dart);
    mdelay(15);
    /* The module takes 40-bit addresses (AirshipDK errata window_base_mask 0xffffffffff; run wlan2-b1: an identity table at IOVA
     * 0x100........ got image_response 7 in 10 ms with no DART fault). The window is mapped at IOVA WL_IOVA instead: L0[0] -> L1,
     * L1[WL_IOVA >> 25 ..] -> one L2 page per 32 MiB. */
    npg = (u32)(wsize >> 14);
    nl2 = (npg + USBPT_DART_ENTRIES - 1) / USBPT_DART_ENTRIES;
    tbytes = (u64)(2 + nl2) * USBPT_DART_PAGE;
    tbuf = memalign(USBPT_DART_PAGE, tbytes);
    if (!tbuf || (win & 0x3fff) || nl2 > 8) {
        say("wlan: boot: no memory for the dart table or an unaligned window, stop\n");
        return;
    }
    memset(tbuf, 0, tbytes);
    {
        u64 *l0 = tbuf, *l1 = (u64 *)((u8 *)tbuf + USBPT_DART_PAGE), *l2 = (u64 *)((u8 *)tbuf + 2 * USBPT_DART_PAGE);

        l0[(WL_IOVA >> USBPT_DART_L0_SHIFT) & 0x7ff] = usbpt_dart_tbl((u64)l1);
        for (u32 k = 0; k < nl2; k++)
            l1[((WL_IOVA >> USBPT_DART_L1_SHIFT) & 0x7ff) + k] = usbpt_dart_tbl((u64)(l2 + (u64)k * USBPT_DART_ENTRIES));
        for (u32 k = 0; k < npg; k++)
            l2[k] = usbpt_dart_pte(win + (u64)k * USBPT_DART_PAGE);
    }
    dc_cvac_range(tbuf, tbytes);
    rc = 0;
    printf("wlan: mark: dart stream install\n");
    mdelay(15);
    rc = usbpt_dart_sid_install(dart_rd, dart_wr, NULL, WL_SID, (u64)tbuf);
    (void)poll("dart tlb flush", g_dart + 0x80, 0x80000000, 0, 100000);
    say("wlan: dart stream %u install rc=%d table 0x%lx (%lu bytes, %u pages at iova 0x%lx) tcr=0x%08x ttbr=0x%08x en=0x%08x ok=%u\n", WL_SID, rc,
        (u64)tbuf, tbytes, npg, (u64)WL_IOVA, rd(g_dart + 0x1000 + 4 * WL_SID), rd(g_dart + 0x1400 + 4 * WL_SID), rd(g_dart + 0xc00),
        usbpt_dart_sid_ok(dart_rd, NULL, WL_SID, (u64)tbuf));
    if (g_stop || rc || !usbpt_dart_sid_ok(dart_rd, NULL, WL_SID, (u64)tbuf)) {
        say("wlan: boot: the dart stream is not installed, stop (nothing was sent to the module)\n");
        return;
    }

    /* 2. RID 01:00.0 -> stream WL_SID in the port's table (slot = stream), bus master on the endpoint */
    v = (rd(g_ecam + 0x18) >> 8) & 0xff;
    wr(g_port + 0x3000 + 4 * WL_SID, 0x80000000 | (WL_SID << 16) | (v << 8));
    say("wlan: rid2sid slot %u = 0x%08x\n", WL_SID, rd(g_port + 0x3000 + 4 * WL_SID));
    wr(F + 0x04, (rd(F + 0x04) & 0xffff) | 0x6);
    say("wlan: 01:00.0 cmd/sts=0x%08x\n", rd(F + 0x04));
    if (g_stop)
        return;

    /* retrain to the target speed (the link came up at 2.5 GT/s; macOS runs this module at 8 GT/s): root port LNKCTL retrain bit, then
     * the training bit of LNKSTA clear and the link still up */
    {
        u32 lc = rd(g_ecam + 0x80);

        wr(g_ecam + 0x80, (lc & 0xffff) | 0x20);
        mdelay(2);
        (void)poll("retrain done (lnksta bit 11 clear)", g_ecam + 0x80, 0x08000000, 0, 200000);
        mdelay(20);
        say("wlan: retrain: root lnkctl/sta 0x%08x -> 0x%08x, linksts 0x%08x\n", lc, rd(g_ecam + 0x80), rd(g_port + 0x208));
        if (!link_up()) {
            say("wlan: boot: the link did not survive the retrain, stop (nothing was sent to the module)\n");
            return;
        }
        say("wlan: endpoint after retrain id=0x%08x lnkctl/sta=0x%08x\n", rd(F), rd(F + 0x80));
    }
    ptm_enable();
    if (g_stop)
        return;

    /* 3. boot flags 0 (normal mode) and the host platform id (chip id | board id << 16), each read back (CentauriTransport::pushFirmware) */
    printf("wlan: mark: boot flags and host platform id\n");
    mdelay(15);
    wr(B + 0x803c, 0);
    say("wlan: boot_mode (boot flags) := 0, reads 0x%08x\n", rd(B + 0x803c));
    {
        int ch = adt_path_offset(adt, "/chosen");
        u32 chip = 0, board = 0, l = 0;
        const void *p;

        if (ch >= 0 && (p = adt_getprop(adt, ch, "chip-id", &l)) && l >= 4)
            memcpy(&chip, p, 4);
        if (ch >= 0 && (p = adt_getprop(adt, ch, "board-id", &l)) && l >= 4)
            memcpy(&board, p, 4);
        v = (chip & 0xffff) | ((board & 0x7fff) << 16);
        wr(B + 0x807c, v);
        say("wlan: host_platform_id := 0x%08x, reads 0x%08x\n", v, rd(B + 0x807c));
    }
    if (g_stop)
        return;

send:
    msi_pa = g_msi_pa ? g_msi_pa : win + plen + 0x4000;
    /* 4. the image table behind the blob, then address, size, doorbell (ashp::acipc::boot_controller::send_image) */
    memset((void *)(win + len), 0, plen - len);
    tbl_pa = win + plen;
    {
        u64 *t = (u64 *)tbl_pa;

        t[0] = WL_IOVA;
        t[1] = plen; /* u32 size, u32 0 */
        t[2] = 0;
        t[3] = 0;
    }
    dc_cvac_range((void *)(win + len), plen - len + 0x4000);
    /* MSI: the ROM announces its answer by MSI (AirshipDK image_interrupt = main) and macOS has MSI enabled before the first image. The
     * port's own MSI capture stays off; the endpoint's MSI address is a page of the mapped window, so the message is a 4-byte DMA write
     * into RAM that raises nothing and can be read back. */
    msi_pa = g_msi_pa = win + plen + 0x4000;
    memset((void *)msi_pa, 0xa5, 0x4000);
    dc_cvac_range((void *)msi_pa, 0x4000);
    wr(F + 0x54, (u32)(WL_IOVA + plen + 0x4000));
    wr(F + 0x58, 0);
    wr(F + 0x5c, 0x4d51);
    wr(F + 0x50, rd(F + 0x50) | 0x00010000);
    say("wlan: endpoint msi cap 0x50=0x%08x addr=0x%08x:%08x data=0x%08x (page pa 0x%lx)\n", rd(F + 0x50), rd(F + 0x58), rd(F + 0x54),
        rd(F + 0x5c), msi_pa);
    if (g_stop)
        return;
    say("wlan: image table at pa 0x%lx iova 0x%lx: { 0x%lx, 0x%lx }\n", tbl_pa, WL_IOVA + plen, (u64)WL_IOVA, plen);
    printf("wlan: mark: image address, size, doorbell\n");
    mdelay(15);
    wr(B + 0x8044, (u32)(WL_IOVA + plen));
    wr(B + 0x8048, (u32)((WL_IOVA + plen) >> 32));
    wr(B + 0x804c, 0x20);
    wr(B + db, 1);
    if (g_stop)
        return;
    say("wlan: image sent\n");

    /* 5. the answer: image_response (1 accepted, 2..7 refused), bounded; the link is checked before every read */
    v = 0;
    for (ms = 0; ms < 12000; ms += 10) {
        if (!link_up()) {
            say("wlan: link went down %u ms after the doorbell (linksts 0x%08x)\n", ms, rd(g_port + 0x208));
            break;
        }
        /* image_response exists in the rom and boot stages only: the stage is read first, and once it is neither, the answer is not read */
        stage = rd(B + 0x8000);
        if (g_stop || (stage != 0 && stage != 1))
            break;
        v = rd(B + 0x8040);
        if (g_stop || v)
            break;
        mdelay(10);
    }
    say("wlan: image_response = 0x%08x after %u ms, exec_stage then %u\n", v, ms, stage);
    if (stage == 2 && !late) /* macOS hands the memswap regions over 3 ms after the os stage shows (`wlan boot <len> 1`: not here) */
        memswap_fn(F + 0x2000, win, 2);
    mdelay(300);
    dc_civac_range((void *)msi_pa, 0x4000);
    say("wlan: msi page after 300 ms: %08x %08x %08x %08x\n", read32(msi_pa), read32(msi_pa + 4), read32(msi_pa + 8), read32(msi_pa + 12));
    say("wlan: dart err 0x100=0x%08x 0x170=0x%08x 0x174=0x%08x, port 0x100=0x%08x\n", rd(g_dart + 0x100), rd(g_dart + 0x170), rd(g_dart + 0x174),
        rd(g_port + 0x100));
    if (link_up()) {
        printf("wlan: mark: exec_stage read after the image\n");
        mdelay(15);
        say("wlan: exec_stage = 0x%08x (0 rom, 1 boot, 2 os, 3 abort, 4 preboot)\n", rd(B + 0x8000));
    }
}

/* ---- wlan fn: a function of the booted module (1 Wi-Fi, 2 Bluetooth), its ACIPC main stage ---- */

#define WL_WC_OFF 0x3100000ull /* the memswap working copies inside the window, 0x400000 apart per function (fn 2: 0x3900000) */

/* The memswap hand-over to a function (CentauriControl::SetupMemSwapRegions 0x457d64, CentauriSubsystem::SetupMemSwapRegion 0x474dc4,
 * InitMemSwapWorkingCopy 0x4754e4, ConfigureEndpointForMemSwap 0x47dd04): the function's region of the secondary memory (the ftab
 * entry `mswc` control, `msww` Wi-Fi, `mswb` Bluetooth; CentauriTransport::createSecondaryFtab) is copied into a buffer of the same
 * length that the function can reach, and that buffer's device address and length go into the function's own configuration space,
 * 0xf88 / 0xf8c / 0xf90. No function reset is part of it. */
static void memswap_fn(u64 F, u64 win, u32 fn)
{
    const u32 *sh = (const u32 *)g_sec_pa;
    u64 wc = win + WL_WC_OFF + (u64)fn * 0x400000;
    u32 off = 0, len = 0, nz = 0, i;

    for (i = 0; g_sec_pa && i < sh[10] && i < 64; i++)
        if (sh[12 + 4 * i] == (fn == 2 ? 0x6277736du : 0x7777736du)) {
            off = sh[13 + 4 * i];
            len = sh[14 + 4 * i];
        }
    if (!len || len > 0x400000 || off + len > 0xfc0000) {
        say("wlan: fn %u memswap: no region\n", fn);
        return;
    }
    dc_civac_range((void *)(g_sec_pa + off), len);
    memcpy((void *)wc, (void *)(g_sec_pa + off), len);
    for (i = 0; i < len; i += 4)
        nz += read32(wc + i) != 0;
    dc_cvac_range((void *)wc, len);
    wr(F + 0xf88, (u32)(WL_IOVA + (wc - win)));
    wr(F + 0xf8c, 0);
    wr(F + 0xf90, len);
    say("wlan: fn %u memswap: region +0x%x len 0x%x (%u non-zero words) copied to iova 0x%lx; cfg 0xf88=0x%08x 0xf8c=0x%08x 0xf90=0x%08x\n", fn,
        off, len, nz, (u64)(WL_IOVA + (wc - win)), rd(F + 0xf88), rd(F + 0xf8c), rd(F + 0xf90));
}

#define WL_IPC_OFF 0x3000000ull /* context info and message rings inside the window, 0x40000 per function */

static const struct wl_fn {
    u32 bar0_pci;                                  /* where macOS puts BAR0 (recon-chip-adt row 28) */
    u16 exec, status, ctx_lo, ctx_hi, win_lo, win_hi, win_sz, ipc_ctl; /* BAR0 offsets, AirshipDK t2026-Centauri{Alpha,Beta}.plist */
    u16 n_tr, n_cr;
} wl_fn[3] = {
    [2] = {0x84000000, 0x18, 0x00, 0x04, 0x08, 0x0c, 0x10, 0x14, 0x107c, 16, 1},
};

/* ---- Bluetooth HCI over the ACIPC 0x300 rings of function 2 (layouts: AirshipDK 26.5.1, the research notes Part 7) ----
 * Ring element: [header][16-byte descriptor][footer]. Descriptor: u32 flags | len << 8 (flags bit 0: out-of-line payload at the
 * address, bit 1: data in header/footer), u64 device address (all ones when none), u16 tag, u8 chain position, u8 status (written
 * by the module on an in-place completion; 0x04 = status code 2 = completed, run wlan2-g3). The Bluetooth rings are in-place: no completion ring, the module writes its answer
 * into the element and moves the ring's tail index. Messages travel through the message transfer ring (index 0, out of line) and
 * are answered on the message completion ring (16-byte descriptor + 16-byte footer). Doorbell (mode index): BAR0 + 0x1000 +
 * 4 * selector = the new head index. */
#define BT_MTR 0x1000u
#define BT_MCR 0x2000u
#define BT_MSG 0x3000u
#define BT_TX 0x4000u /* hci-tx: id 1, 5 elements, footer 260 */
#define BT_RX 0x5000u /* hci-rx: id 7, 17 elements, footer 260 */
#define BT_ESZ 0x114u
#define BT_TX_N 5u
#define BT_RX_N 17u
#define BT_TX_ID 1u
#define BT_RX_ID 7u

static struct {
    u64 pa, io, bar;
    u16 mtr_head, mcr_tail, tx_head, tx_tail, rx_tail, rx_head, dbg_seen;
    bool rings;
} g_bt;

/* the other rings of t2026-CentauriBeta.plist: id (== index slot == doorbell selector), elements, footer bytes. Receive rings are
 * ids 7..13 and 15. debug-rx comes first: its memory is at BT_MORE. */
#define BT_MORE 0x8000u
static const struct {
    u8 id, n;
    u16 footer;
} bt_ring[] = {{12, 128, 1024}, {8, 9, 2592}, {2, 9, 2592}, {10, 17, 256}, {4, 17, 256}, {11, 9, 268}, {5, 9, 260},
               {6, 5, 1024},    {13, 17, 260}, {9, 9, 724},  {3, 9, 724},   {15, 9, 1304}, {14, 9, 1304}};

static u16 *bt_idx(u32 array, u32 slot) /* 0 completion heads, 1 transfer tails, 2 completion tails, 3 transfer heads */
{
    static const u16 off[4] = {0x78, 0x7a, 0x9a, 0x9c}; /* as cmd_fn lays them out: 1 completion ring, 16 transfer rings */

    return (u16 *)(g_bt.pa + off[array] + 2 * slot);
}

static u16 bt_idx_rd(u32 array, u32 slot)
{
    dc_civac_range((void *)g_bt.pa, 0x100);
    return *bt_idx(array, slot);
}

static void bt_idx_wr(u32 array, u32 slot, u16 v)
{
    *bt_idx(array, slot) = v;
    dc_cvac_range((void *)g_bt.pa, 0x100);
}

static void bt_td(u8 *e, u32 flags, u32 len, u64 addr, u16 tag)
{
    u32 w0 = flags | (len << 8), w3 = tag;

    memcpy(e, &w0, 4);
    memcpy(e + 4, &addr, 8);
    memcpy(e + 12, &w3, 4);
}

/* one message through the message transfer ring; its completion descriptor is printed; true when the status code is 2 */
static bool bt_msg(const char *what, const u8 *msg, u32 len)
{
    u16 i = g_bt.mtr_head, h = 0;
    u8 *buf = (u8 *)(g_bt.pa + BT_MSG + i * 0x40u), *cd;
    u32 ms, w[8];

    memset(buf, 0, 0x40);
    memcpy(buf, msg, len);
    bt_td((u8 *)(g_bt.pa + BT_MTR + i * 16u), 1, len, g_bt.io + BT_MSG + i * 0x40u, i);
    dc_cvac_range((void *)(g_bt.pa + BT_MTR), 0x3000);
    g_bt.mtr_head = (i + 1) % 16;
    bt_idx_wr(3, 0, g_bt.mtr_head);
    wr(g_bt.bar + 0x1000, g_bt.mtr_head);
    for (ms = 0; ms < 1000 && !g_stop && link_up(); ms += 5) {
        h = bt_idx_rd(0, 0);
        if (h != g_bt.mcr_tail)
            break;
        mdelay(5);
    }
    if (h == g_bt.mcr_tail) {
        say("wlan: bt %s: no completion in %u ms; ipc_status %u exec_stage %u mtr tail %u\n", what, ms, rd(g_bt.bar + 0x00), rd(g_bt.bar + 0x18),
            bt_idx_rd(1, 0));
        return false;
    }
    cd = (u8 *)(g_bt.pa + BT_MCR + g_bt.mcr_tail * 32u);
    dc_civac_range((void *)(g_bt.pa + BT_MCR), 0x1000);
    memcpy(w, cd, 32);
    say("wlan: bt %s: completion after %u ms, mcr head %u, mtr tail %u: %08x %08x %08x %08x | %08x %08x %08x %08x\n", what, ms, h, bt_idx_rd(1, 0),
        w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    g_bt.mcr_tail = (g_bt.mcr_tail + 1) % 16;
    bt_idx_wr(2, 0, g_bt.mcr_tail);
    return ((cd[1] >> 1) & 7) == 2; /* status code 2: completed (run wlan2-g2; io status 0 in tr_transfer_tracker, AirshipDK 0x284cd8) */
}

/* the 0x34-byte transfer-ring open message (ring_manager::send_tr_open_message, AirshipDK 0x288fd0) for an in-place ring */
static bool bt_open(const char *what, u16 id, u32 off, u16 n, u32 footer)
{
    u8 m[0x34];
    u32 v = footer / 4, sh = 0;

    while (sh < 4 && v && !(v & 1)) { /* errata ring_header_footer_scaling: value and shift (acipc compute_hdrftr_size_fields 0x26e344) */
        v >>= 1;
        sh++;
    }
    memset(m, 0, sizeof m);
    m[0] = 1;                                  /* transfer ring open */
    m[1] = 0;                                  /* header size field */
    m[2] = (u8)v;                              /* footer size field */
    m[3] = (u8)(sh << 4);                      /* header shift | footer shift << 4 */
    memcpy(m + 0x04, &id, 2);                  /* ring id */
    memcpy(m + 0x06, &id, 2);                  /* its slot in the index arrays (index_array_vector == id on this chip) */
    memcpy(m + 0x08, &(u64){g_bt.io + off}, 8); /* ring memory */
    memset(m + 0x10, 0xff, 8);                 /* no attached buffer */
    memcpy(m + 0x18, &n, 2);                   /* elements */
    memcpy(m + 0x1a, &(u16){0xffff}, 2);       /* completion ring: none, in-place */
    memcpy(m + 0x1c, &id, 2);                  /* doorbell selector (== id on this chip) */
    memcpy(m + 0x1e, &(u16){0x0040}, 2);       /* flags: bit 6 in_place */
    /* 0x20 u32 priority 0, 0x24 u16 MSI vector 0, 0x26.. interrupt moderation and accumulation 0 */
    say("wlan: bt %s open: %02x %02x %02x %02x id %u ring 0x%llx n %u flags 0x40\n", what, m[0], m[1], m[2], m[3], id, (u64)(g_bt.io + off), n);
    return bt_msg(what, m, sizeof m);
}

static void bt_rings(bool more)
{
    u32 i, off = BT_MORE;

    g_bt.mtr_head = g_bt.mcr_tail = g_bt.tx_head = g_bt.tx_tail = g_bt.rx_tail = 0;
    if (!bt_open("hci-rx", BT_RX_ID, BT_RX, BT_RX_N, 260) || g_stop)
        return;
    if (!bt_open("hci-tx", BT_TX_ID, BT_TX, BT_TX_N, 260) || g_stop)
        return;
    /* receive: every free element is queued empty (EnqueueRxByFooterMem: no buffer, no header, no footer data), tag = index */
    for (i = 0; i < BT_RX_N - 1; i++)
        bt_td((u8 *)(g_bt.pa + BT_RX + i * BT_ESZ), 0, 0, ~0ull, (u16)i);
    dc_cvac_range((void *)(g_bt.pa + BT_RX), BT_RX_N * BT_ESZ);
    g_bt.rx_head = BT_RX_N - 1;
    bt_idx_wr(3, BT_RX_ID, BT_RX_N - 1);
    wr(g_bt.bar + 0x1000 + 4 * BT_RX_ID, BT_RX_N - 1);
    mdelay(20);
    say("wlan: bt rings open; hci-rx queued %u; ipc_status %u exec_stage %u; rx tail %u tx tail %u\n", BT_RX_N - 1, rd(g_bt.bar + 0x00),
        rd(g_bt.bar + 0x18), bt_idx_rd(1, BT_RX_ID), bt_idx_rd(1, BT_TX_ID));
    g_bt.rings = !g_stop;
    if (!more)
        return;
    for (i = 0; i < sizeof bt_ring / sizeof bt_ring[0] && !g_stop; i++) {
        u32 id = bt_ring[i].id, n = bt_ring[i].n, esz = 16 + bt_ring[i].footer, k;

        if (!bt_open("ring", (u16)id, off, (u16)n, bt_ring[i].footer))
            break;
        if (id >= 7 && id != 14) {
            for (k = 0; k < n - 1; k++)
                bt_td((u8 *)(g_bt.pa + off + k * esz), 0, 0, ~0ull, (u16)k);
            dc_cvac_range((void *)(g_bt.pa + off), n * esz);
            bt_idx_wr(3, id, (u16)(n - 1));
            wr(g_bt.bar + 0x1000 + 4 * id, n - 1);
        }
        off += (n * esz + 0xfff) & ~0xfffu;
    }
}

/* `wlan fn 2 0x30000`: what the function left in host RAM and in its configuration space: the transfer tails of the 16 rings, the
 * memswap and boot-stage words, the DART error words, and the debug-rx elements from <from> on (default: since the last call; the
 * ring is not refilled: 127 elements a boot), 32 bytes a line as eight little-endian words */
static void bt_post(u64 from)
{
    u64 F = g_ecam + 0x102000, e;
    u16 t = bt_idx_rd(1, 12), k;
    u32 w[8], len;

    dc_civac_range((void *)g_bt.pa, 0x100);
    memcpy(w, bt_idx(1, 0), 32);
    say("wlan: bt tails %08x %08x %08x %08x %08x %08x %08x %08x; cfg 0xf80=0x%08x 0xf84=0x%08x 0xf88=0x%08x 0xf90=0x%08x; dart err 0x%08x 0x%08x 0x%08x\n",
        w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], rd(F + 0xf80), rd(F + 0xf84), rd(F + 0xf88), rd(F + 0xf90), rd(g_dart + 0x100),
        rd(g_dart + 0x170), rd(g_dart + 0x174));
    for (k = from ? (u16)from : g_bt.dbg_seen; k < t && k < 127; k++) {
        e = g_bt.pa + BT_MORE + k * 0x410u;
        dc_civac_range((void *)e, 0x410);
        len = read32(e) >> 8;
        say("wlan: bt debug-rx el %u len %u\n", k, len);
        for (u32 i = 16; i < 16 + len && i < 0x410; i += 32)
            say("%08x%08x%08x%08x%08x%08x%08x%08x\n", read32(e + i), read32(e + i + 4), read32(e + i + 8), read32(e + i + 12), read32(e + i + 16),
                read32(e + i + 20), read32(e + i + 24), read32(e + i + 28));
    }
    g_bt.dbg_seen = k;
}

/* LE Advertising Reports seen by the hci-rx drain: total and the first distinct addresses with their last RSSI */
static struct {
    u32 reports, other, n;
    struct {
        u8 a[6], type;
        s8 rssi;
        u16 seen;
    } dev[16];
} g_adv;

static void bt_adv(const u8 *p, u32 len) /* p: the event parameters after 0x3e, len, subevent 0x02 */
{
    u32 k, i, j = 1;

    for (k = 0; k < p[0] && j + 9 <= len; k++) {
        const u8 *a = p + j + 2;
        u32 d = p[j + 8];

        if (j + 10 + d > len)
            break;
        g_adv.reports++;
        for (i = 0; i < g_adv.n && memcmp(g_adv.dev[i].a, a, 6); i++)
            ;
        if (i == g_adv.n && g_adv.n < 16)
            memcpy(g_adv.dev[g_adv.n++].a, a, 6);
        if (i < g_adv.n) {
            g_adv.dev[i].type = p[j + 1];
            g_adv.dev[i].rssi = (s8)p[j + 9 + d];
            g_adv.dev[i].seen++;
        }
        j += 10 + d;
    }
}

/* every new hci-rx element: an advertising report is counted, any other event printed; the element is queued again (empty).
 * Returns true when it was the Command Complete for opcode. */
static bool bt_rx(u16 opcode, u32 ms)
{
    u16 t = bt_idx_rd(1, BT_RX_ID);
    bool done = false;

    while (t != g_bt.rx_tail && t < BT_RX_N) {
        u8 *r = (u8 *)(g_bt.pa + BT_RX + g_bt.rx_tail * BT_ESZ), *q = r + 16;
        u32 w[4], len, k, n;
        char hex[3 * 24 + 1];

        dc_civac_range(r, BT_ESZ);
        memcpy(w, r, 16);
        len = w[0] >> 8;
        if (len >= 4 && q[0] == 0x3e && q[2] == 0x02) {
            bt_adv(q + 3, len - 3);
        } else {
            n = len < 24 ? len : 24;
            for (k = 0; k < n; k++)
                snprintf(hex + 3 * k, 4, "%02x ", q[k]);
            hex[3 * n] = 0;
            if (opcode)
                say("wlan: bt rx %u ms el %u st %02x len %u: %s\n", ms, g_bt.rx_tail, r[15], len, hex);
            else
                g_adv.other++;
        }
        if (opcode && len >= 6 && q[0] == 0x0e && q[3] == (u8)opcode && q[4] == (u8)(opcode >> 8)) {
            done = true;
            say("wlan: bt HCI Command Complete for 0x%04x: status 0x%02x\n", opcode, q[5]);
            if (opcode == 0x1001 && len >= 14)
                say("wlan: bt local version: hci_ver %u hci_rev 0x%04x lmp_ver %u manufacturer 0x%04x lmp_subver 0x%04x\n", q[6],
                    q[7] | q[8] << 8, q[9], q[10] | q[11] << 8, q[12] | q[13] << 8);
            if (opcode == 0x1009 && len >= 12)
                say("wlan: bt BD_ADDR %02x:%02x:%02x:%02x:%02x:%02x\n", q[11], q[10], q[9], q[8], q[7], q[6]);
            if (opcode == 0x1005 && len >= 13)
                say("wlan: bt buffers: acl %u x %u, sco %u x %u\n", q[6] | q[7] << 8, q[9] | q[10] << 8, q[8], q[11] | q[12] << 8);
            if (opcode == 0x2002 && len >= 9)
                say("wlan: bt le buffers: %u x %u\n", q[6] | q[7] << 8, q[8]);
        }
        g_bt.rx_tail = (g_bt.rx_tail + 1) % BT_RX_N;
        /* queue the slot at the host head again; it was read before (or never queued) */
        bt_td((u8 *)(g_bt.pa + BT_RX + g_bt.rx_head * BT_ESZ), 0, 0, ~0ull, g_bt.rx_head);
        dc_cvac_range((void *)(g_bt.pa + BT_RX + g_bt.rx_head * BT_ESZ), BT_ESZ);
        g_bt.rx_head = (g_bt.rx_head + 1) % BT_RX_N;
        bt_idx_wr(3, BT_RX_ID, g_bt.rx_head);
        wr(g_bt.bar + 0x1000 + 4 * BT_RX_ID, g_bt.rx_head);
    }
    return done;
}

/* `wlan fn 2 <0x10000 | plen << 24 | opcode> [params]`: one HCI command, its plen (0..63) parameter bytes the little-endian
 * bytes of params (repeated past 8), in the footer of an hci-tx element; events are read from hci-rx until its Command Complete.
 * `wlan fn 2 <0x20000 | ms>`: hci-rx only, for ms (at most 15000): the advertising reports are counted */
static void bt_hci(u32 start, u64 params)
{
    u16 opcode = (u16)start, t;
    u32 ms, plen = (start >> 24) & 0x3f, lim = 3000, i, st;
    u8 *e = (u8 *)(g_bt.pa + BT_TX + g_bt.tx_head * BT_ESZ);
    bool done = false;

    if (!g_bt.rings) {
        say("wlan: bt: the rings are not open (wlan fn 2 2 first)\n");
        return;
    }
    if (start >> 16 == 3) {
        bt_post(params);
        return;
    }
    if (start >> 16 == 2) {
        lim = opcode < 15000 ? opcode : 15000;
        opcode = 0;
        memset(&g_adv, 0, sizeof g_adv);
    } else {
        if (opcode == 0xfc06 && !params) { /* the machine's own address: /chosen mac-address-bluetooth0, as the ADT holds it */
            int ch = adt_path_offset(adt, "/chosen");
            u32 l = 0;
            const void *p = ch < 0 ? NULL : adt_getprop(adt, ch, "mac-address-bluetooth0", &l);

            if (p && l >= 6)
                memcpy(&params, p, 6);
        }
        memset(e, 0, BT_ESZ);
        bt_td(e, 2, 3 + plen, ~0ull, g_bt.tx_head);
        e[16] = (u8)opcode;
        e[17] = (u8)(opcode >> 8);
        e[18] = (u8)plen;
        for (i = 0; i < plen; i++) /* parameters longer than 8 bytes repeat the 8; 0xfc06 with none: the ADT's address */
            e[19 + i] = (u8)(params >> (8 * (i & 7)));
        dc_cvac_range(e, BT_ESZ);
        g_bt.tx_head = (g_bt.tx_head + 1) % BT_TX_N;
        bt_idx_wr(3, BT_TX_ID, g_bt.tx_head);
        wr(g_bt.bar + 0x1000 + 4 * BT_TX_ID, g_bt.tx_head);
        say("wlan: bt hci cmd 0x%04x plen %u sent: tx head %u\n", opcode, plen, g_bt.tx_head);
    }
    for (ms = 0; ms < lim && !g_stop && !done && link_up(); ms += 5) {
        t = bt_idx_rd(1, BT_TX_ID);
        if (t != g_bt.tx_tail && t < BT_TX_N) {
            dc_civac_range((void *)(g_bt.pa + BT_TX), BT_TX_N * BT_ESZ);
            say("wlan: bt hci-tx done %u ms, tail %u, status %02x\n", ms, t, *(u8 *)(g_bt.pa + BT_TX + g_bt.tx_tail * BT_ESZ + 15));
            g_bt.tx_tail = t;
        }
        done = bt_rx(opcode, ms);
        if (!opcode && ms % 100 == 0 && (st = rd(g_bt.bar + 0x18)) != 2) {
            say("wlan: bt exec_stage %u at %u ms of the watch\n", st, ms);
            break;
        }
        if (!done)
            mdelay(5);
    }
    if (!opcode) {
        say("wlan: bt watch %u ms: %u advertising reports, %u distinct addresses, %u other events\n", ms, g_adv.reports, g_adv.n, g_adv.other);
        for (i = 0; i < g_adv.n && i < 12; i++)
            say("wlan: bt adv %02x:%02x:%02x:%02x:%02x:%02x type %u rssi %d seen %u\n", g_adv.dev[i].a[5], g_adv.dev[i].a[4],
                g_adv.dev[i].a[3], g_adv.dev[i].a[2], g_adv.dev[i].a[1], g_adv.dev[i].a[0], g_adv.dev[i].type, g_adv.dev[i].rssi,
                g_adv.dev[i].seen);
    } else if (!done)
        say("wlan: bt hci cmd 0x%04x: no Command Complete in %u ms; ipc_status %u exec_stage %u tx tail %u rx tail %u\n", opcode, ms,
            rd(g_bt.bar + 0x00), rd(g_bt.bar + 0x18), bt_idx_rd(1, BT_TX_ID), bt_idx_rd(1, BT_RX_ID));
}

static void cmd_fn(u32 fn, u32 start, u64 params)
{
    const struct wl_fn *f = fn < 3 ? &wl_fn[fn] : NULL;
    u64 F, B, win = 0, wsize = 0, ctx_pa, ctx_io;
    u32 id, sid = fn + 1, st, v, ms, bus;

    if (!f || !f->bar0_pci || !windows() || !link_up() || !g_dart || !g_msi_pa) {
        say("wlan: fn %u: not supported, no link, or the module was not booted by `wlan boot`\n", fn);
        return;
    }
    if (fn == 2 && start >= 0x10000) { /* an HCI command, or an hci-rx watch, over the open rings */
        bt_hci(start, params);
        return;
    }
    sideload_window_get(&win, &wsize);
    bus = (rd(g_ecam + 0x18) >> 8) & 0xff;
    F = g_ecam + ((u64)bus << 20) + ((u64)fn << 12);
    id = rd(F);
    say("wlan: fn %u id=0x%08x class=0x%08x cmd/sts=0x%08x cfg 0xf80=0x%08x 0xf84=0x%08x 0xf88=0x%08x 0xf8c=0x%08x 0xf90=0x%08x\n", fn, id,
        rd(F + 8), rd(F + 4), rd(F + 0xf80), rd(F + 0xf84), rd(F + 0xf88), rd(F + 0xf8c), rd(F + 0xf90));
    if (g_stop || (id & 0xffff) != 0x106b || (id >> 16) != 0x1901 + fn)
        return;
    /* BAR0, the function's own stream (the same table as the control function's), bus master, MSI into the RAM page */
    if (rd(F + 0x10) != (f->bar0_pci | 0xc)) {
        wr(F + 0x04, rd(F + 0x04) & 0xfff8);
        wr(F + 0x10, 0xffffffff);
        say("wlan: fn %u bar0 sizes as 0x%08x\n", fn, rd(F + 0x10));
        wr(F + 0x10, f->bar0_pci);
        wr(F + 0x14, 0);
    }
    if (!(rd(g_dart + 0x1400 + 4 * sid) & 1)) {
        u32 ttbr = rd(g_dart + 0x1400 + 4 * WL_SID);

        wr(g_dart + 0x1400 + 4 * sid, ttbr);
        wr(g_dart + 0x1000 + 4 * sid, USBPT_DART_TCR);
        wr(g_dart + 0xc00, 1u << sid);
        wr(g_dart + 0x80, USBPT_DART_TLB_FLUSH_SID(sid));
        (void)poll("dart tlb flush", g_dart + 0x80, 0x80000000, 0, 100000);
    }
    wr(g_port + 0x3000 + 4 * sid, 0x80000000 | (sid << 16) | (bus << 8) | fn);
    wr(F + 0x54, (u32)(WL_IOVA + (g_msi_pa - win)) + 0x10 * fn);
    wr(F + 0x58, 0);
    wr(F + 0x5c, 0x4d50 + fn);
    wr(F + 0x50, rd(F + 0x50) | 0x00010000);
    wr(F + 0x04, (rd(F + 0x04) & 0xffff) | 0x6);
    say("wlan: fn %u bar0=0x%08x cmd/sts=0x%08x msi=0x%08x rid2sid[%u]=0x%08x dart tcr=0x%08x ttbr=0x%08x en=0x%08x\n", fn, rd(F + 0x10),
        rd(F + 4), rd(F + 0x50), sid, rd(g_port + 0x3000 + 4 * sid), rd(g_dart + 0x1000 + 4 * sid), rd(g_dart + 0x1400 + 4 * sid),
        rd(g_dart + 0xc00));
    if (g_stop)
        return;
    B = WL_PCI_TO_CPU + f->bar0_pci;
    printf("wlan: mark: fn %u exec_stage read at bar0+0x%x\n", fn, f->exec);
    mdelay(15);
    st = rd(B + f->exec);
    say("wlan: fn %u exec_stage = 0x%08x\n", fn, st);
    if (g_stop || st != 2)
        return; /* the main-stage registers exist in the os stage only */
    printf("wlan: mark: fn %u ipc_status read\n", fn);
    mdelay(15);
    v = rd(B + f->status);
    say("wlan: fn %u ipc_status = 0x%08x\n", fn, v);
    if (g_stop || !start)
        return;
    if (v != 0) {
        say("wlan: fn %u: ipc_status is not 0, the start is not attempted\n", fn);
        return;
    }
    if (!(start & 0x100) && !rd(F + 0xf90)) /* not handed over at the os stage (`wlan boot <len> 1`); m | 0x100: not at all */
        memswap_fn(F, win, fn);
    start &= 0xff;

    /* The context info of ACIPC 0x300 as acipc_driver::setup_main_ipc_stage fills it (AirshipDK 0x241654; the same 0x68-byte layout
     * as Linux hci_bcm4377's bcm4377_context): the four index arrays behind the 16-byte peripheral info, the message completion
     * ring and the message transfer ring, 16 entries each of 16 bytes plus footer (MCR footer 16 bytes = 4 units). */
    ctx_pa = win + WL_IPC_OFF + (u64)fn * 0x40000;
    ctx_io = WL_IOVA + WL_IPC_OFF + (u64)fn * 0x40000;
    memset((void *)ctx_pa, 0, 0x80000);
    {
        u8 *c = (u8 *)ctx_pa;
        u32 a = 0x78;

        *(u16 *)(c + 0x00) = 0x300;
        *(u16 *)(c + 0x02) = 0x68;
        *(u64 *)(c + 0x08) = ctx_io + 0x68;
        *(u64 *)(c + 0x10) = ctx_io + a; /* completion ring heads */
        a += 2 * f->n_cr;
        *(u64 *)(c + 0x18) = ctx_io + a; /* transfer ring tails */
        a += 2 * f->n_tr;
        *(u64 *)(c + 0x20) = ctx_io + a; /* completion ring tails */
        a += 2 * f->n_cr;
        *(u64 *)(c + 0x28) = ctx_io + a; /* transfer ring heads */
        *(u16 *)(c + 0x30) = f->n_cr;
        *(u16 *)(c + 0x32) = f->n_tr;
        memcpy(c + 0x34, &(u64){ctx_io + 0x2000}, 8); /* message completion ring */
        memcpy(c + 0x3c, &(u64){ctx_io + 0x1000}, 8); /* message transfer ring */
        *(u16 *)(c + 0x44) = 16;
        *(u16 *)(c + 0x46) = 16;
        *(u16 *)(c + 0x48) = 0;      /* mtr doorbell selector */
        *(u16 *)(c + 0x4a) = 0xffff; /* mcr: none */
        *(u16 *)(c + 0x4c) = 0;
        *(u16 *)(c + 0x4e) = 0;
        c[0x50] = 0;
        c[0x51] = 0;
        c[0x52] = 0;
        c[0x53] = 4;
    }
    dc_cvac_range((void *)ctx_pa, 0x80000);
    /* acipc_driver::main_ipc_state_machine (0x244418): status 0 -> control 1 -> status 1 -> window, context address, control 2 -> status 2 */
    printf("wlan: mark: fn %u ipc_control = 1\n", fn);
    mdelay(15);
    wr(B + f->ipc_ctl, 1);
    for (ms = 0, v = 0; ms < 2000 && !g_stop && link_up(); ms += 5) {
        v = rd(B + f->status);
        if (v != 0)
            break;
        mdelay(5);
    }
    say("wlan: fn %u ipc_status = %u after control 1 and %u ms\n", fn, v, ms);
    if (g_stop || v != 1)
        return;
    wr(B + f->win_lo, 0);
    wr(B + f->win_hi, 0);
    wr(B + f->win_sz, 0xffffffff);
    wr(B + f->ctx_lo, (u32)ctx_io);
    wr(B + f->ctx_hi, (u32)(ctx_io >> 32));
    wr(B + f->ipc_ctl, 2);
    for (ms = 0; ms < 2000 && !g_stop && link_up(); ms += 5) {
        v = rd(B + f->status);
        if (v != 1)
            break;
        mdelay(5);
    }
    dc_civac_range((void *)ctx_pa, 0x4000);
    say("wlan: fn %u ipc_status = %u after control 2 and %u ms; exec_stage 0x%08x; peripheral info %08x %08x %08x %08x; index words %04x %04x %04x %04x\n",
        fn, v, ms, rd(B + f->exec), read32(ctx_pa + 0x68), read32(ctx_pa + 0x6c), read32(ctx_pa + 0x70), read32(ctx_pa + 0x74),
        read16(ctx_pa + 0x78), read16(ctx_pa + 0x7a), read16(ctx_pa + 0x7c), read16(ctx_pa + 0x7e));
    dc_civac_range((void *)g_msi_pa, 0x4000);
    say("wlan: msi page: %08x %08x %08x %08x %08x %08x %08x %08x %08x\n", read32(g_msi_pa), read32(g_msi_pa + 4), read32(g_msi_pa + 8),
        read32(g_msi_pa + 12), read32(g_msi_pa + 0x10), read32(g_msi_pa + 0x14), read32(g_msi_pa + 0x18), read32(g_msi_pa + 0x1c),
        read32(g_msi_pa + 0x20));
    if (fn == 2 && start >= 2 && v == 2 && !g_stop) {
        g_bt.pa = ctx_pa;
        g_bt.io = ctx_io;
        g_bt.bar = B;
        g_bt.rings = false;
        bt_rings(start == 2);
    }
}

int wlan_up_cmd(u32 sub, u64 arg, bool has_arg, u64 arg2, u64 arg3, char *text, u32 cap)
{
    u32 from = g_len;

    text[0] = 0;
    if (!g_log)
        g_log = malloc(LOG_CAP);
    if (!g_log) {
        snprintf(text, cap, "wlan: no memory for the log\n");
        return -1;
    }
    if (sub == WLAN_SUB_LOG) {
        u32 chunk = cap - 64, off = (u32)arg * chunk, n;

        if (off >= g_len) {
            snprintf(text, cap, "wlan: log end (%u bytes)\n", g_len);
            return 0;
        }
        n = g_len - off < chunk ? g_len - off : chunk;
        memcpy(text, g_log + off, n);
        text[n] = 0;
        return 0;
    }
    if (mrs(ISR_EL1) & ISR_A) {
        snprintf(text, cap, "wlan: an SError is pending, nothing done\n");
        return -1;
    }
    g_stop = false;
    if (sub == WLAN_SUB_UP)
        cmd_up(has_arg ? (u32)arg : 3);
    else if (sub == WLAN_SUB_PORT)
        cmd_port(has_arg && arg && arg <= 3000 ? (u32)arg : 500, false);
    else if (sub == WLAN_SUB_REENUM)
        cmd_port(has_arg && arg && arg <= 3000 ? (u32)arg : 500, true);
    else if (sub == WLAN_SUB_CFG)
        cmd_cfg();
    else if (sub == WLAN_SUB_FN)
        cmd_fn((u32)arg, (u32)arg2, arg3);
    else if (sub == WLAN_SUB_BOOT)
        cmd_boot(arg, arg2 != 0);
    else if (sub == WLAN_SUB_STAT)
        cmd_stat(arg, arg2);
    else if (sub == WLAN_SUB_ROM)
        cmd_rom(has_arg ? (u32)arg : 1);
    tail(from, text, cap);
    return g_stop ? -1 : 0;
}
#else
typedef int wlan_up_not_built;
#endif
