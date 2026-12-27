/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See wlan_boot.h. The register sequence is wlan_up.c's (the probe that proved it, runs wlan2-a7 .. i8); the comments there carry the
 * evidence for every value and are not repeated here. Differences from the probe: the blob is the guest's buffer (the ESP file), the
 * module's memory is one EL2-held block outside the guest's stage 2, stream 1 (control) and stream 3 (Bluetooth) have their own tables,
 * stream 3 maps the guest's RAM at IOVA = PA - WLAN_BOOT_DMA_OFFSET, and the Bluetooth function's main stage is not started (ipc_status
 * stays 0 for the guest's driver). */
#include "dbg/dbg_config.h"
#ifdef WLAN_BOOT
#include "wlan_boot.h"
#include "adt.h"
#include "apcie_smc_gp13.h"
#include "soc/t6050/apcie_t6050_bringup.h"
#include "soc/t6050/apcie_t6050_params.h"
#include "apcie_tunables.h"
#include "dbg/dbg_mbox.h"
#include "dbg/dbg_util.h"
#include "el2_guest.h"
#include "el2_guest_cfg.h"
#include "el2_mmio.h"
#include "el2_stage2.h"
#include "el2_vcpu.h"
#include "el2_vgic.h"
#include "fwpin.h"
#include "exception.h"
#include "malloc.h"
#include "obslot_boot.h"
#include "obslot_boot_hw.h"
#include "memory.h"
#include "pmgr.h"
#include "sha256.h"
#include "smc_engine.h"
#include "string.h"
#include "ui_mtp.h"
#include "usbpt_dart.h"
#include "utils.h"
#include "vsprintf.h"
#include "aic.h"
#include "wlan_dart.h"
#include "wlan_plan.h"
#include "wlan_retry.h"
#include "wlan_fnrst.h"
#include "wlan_msi.h"
#include "wlan_vcfg.h"
#include <stdarg.h>

#define ISR_A BIT(8)
#define BLOCK WLAN_PLAN_BLOCK

struct smc_engine *cpuperf_smc_engine(u64 *win); /* cpuperf_boot.c */
bool cpuperf_smc_borrow(bool take, u32 wait_us); /* cpuperf_boot.c: the engine is the WLAN client's while taken */

/* PCI addresses EL2 gives the module (apcie0 `ranges`: PCI 0x80000000 = CPU 0xb80000000) and the module's register offsets
 * (AirshipDK t2026-CentauriControl.plist / -Beta.plist, as wlan_up.c uses them) */
#define PCI_TO_CPU 0xb00000000ull
#define BAR0_CTL 0x84020000u
#define BAR4_CTL 0x82000000u
#define BAR0_BT 0x84000000u
#define B_CTL (PCI_TO_CPU + BAR0_CTL)
#define B_BT (PCI_TO_CPU + BAR0_BT)
#define SID_CTL 1u
#define SID_BT 3u
/* WLAN_FN1 (wifi1): the Wi-Fi function 01:00.1, BAR0 64 KiB right after the Bluetooth one, stream 2 (function + 1, as macOS numbers them) */
#define BAR0_WIFI 0x84010000u
#define B_WIFI (PCI_TO_CPU + BAR0_WIFI)
#define SID_WIFI 2u
#ifdef WLAN_FN1
#define FN1 true
#else
#define FN1 false
#endif
_Static_assert(B_WIFI == WLAN_BOOT_BAR1_IPA, "the guest's window is the identity of the two BARs");

#ifdef WLAN_S3_SUPER
#define S3_SUPER true
#else
#define S3_SUPER false
#endif
#ifdef WLAN_S3_TRAP
#define S3_TRAP true
#else
#define S3_TRAP false
#endif
#ifdef WLAN_S3_ZALIAS
#define S3_ZALIAS true
#else
#define S3_ZALIAS false
#endif

static u8 *g_held;
static u64 g_held_size, g_bt_tbl_bytes, g_win_base, g_win_size; /* g_bt_tbl_bytes: the stream 3 table's buffer (WLAN_S3_TRAP: with the catch-all's room, wlan_plan_bt_bytes) */
static u32 g_state;
static bool g_called, g_unmapped;
#define FW_COPY_SIZE ((IO_BLOB_MAX + BLOCK - 1) & ~(BLOCK - 1)) /* the EL2-held copy of the firmware blob (installer plan 5.2); the guest never sees these pages */
static u64 g_fw_off;    /* its offset in the held block (after the stream table, and after the Wi-Fi working copy with WLAN_FN1) */
static u64 g_wwc_off;   /* WLAN_FN1: the Wi-Fi working copy's offset in the held block (after the stream table) */
static bool g_fn1_up;   /* the Wi-Fi function is the guest's (device 00:01.0) */
static u32 g_fn1_msi;   /* offset of its real MSI capability, 0: none */
static struct wlan_boot_log *g_log;
#define LOG_CAP 0x8000u
#define POLL_CAP 0x2000u /* the poll's own text (wlan_boot_log::poll_*), after the main text: its lines must not eat the main log's budget */

#define TBL_MAX 16u /* stream 1: L0, L1 and the L2 pages of the blob and of the secondary memory; stream 3: L0, L1 and the L2 pages of the working copy and the window's ends (WLAN_S3_SUPER: and of the blob and the secondary memory) */
struct tbl_pg {
    const char *name;
    u8 *p, *snap;
    u32 crc;
    bool bad; /* differs from the snapshot now */
};
static struct tbl_pg g_tbl[TBL_MAX];
static u32 g_tbl_n;
static u32 *g_scratch[WLAN_TRAP_CLASSES]; /* WLAN_S3_TRAP: the scratch data pages in the held block */
static u32 g_trap_n[WLAN_TRAP_CLASSES];   /* words of each that differ from the marker, at the latest poll */
static u8 *g_snap; /* EL2-private copies of the pages, outside the held block (a stray write over the block must not reach them too) */

static void __attribute__((format(printf, 1, 2))) say(const char *fmt, ...)
{
    va_list ap;
    u32 left;
    int n;

    if (!g_log)
        return;
    left = g_log->cap - g_log->len;
    if (left < 2)
        return;
    va_start(ap, fmt);
    n = vsnprintf(g_log->text + g_log->len, left, fmt, ap);
    va_end(ap);
    if (n > 0)
        g_log->len += (u32)n < left ? (u32)n : left - 1;
}

/* ---- MMIO: guarded on the boot core at launch (a fault stops the bring-up), plain inside the hypercall (only registers the probe proved) ---- */

static bool g_guard, g_stop;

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
        *esr = mrs(ESR_EL2);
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
        *esr = mrs(ESR_EL2);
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
    if (!g_guard)
        return read32(pa);
    rc = io_rd(NULL, pa, 4, &v, &esr);
    if (rc) {
        say("wlan-boot: read 0x%lx %s esr=0x%lx: stop\n", pa, rc == 2 ? "serror" : "fault", esr);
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
    if (!g_guard) {
        write32(pa, v);
        sysop("dsb sy");
        return;
    }
    rc = io_wr32(NULL, pa, v, &esr);
    if (rc) {
        say("wlan-boot: write 0x%lx = 0x%08x %s esr=0x%lx: stop\n", pa, v, rc == 2 ? "serror" : "fault", esr);
        g_stop = true;
    }
}

static void rmw(u64 pa, u32 set, u32 clr)
{
    u32 old = rd(pa);

    wr(pa, (old | set) & ~clr);
}

static bool poll(const char *what, u64 pa, u32 mask, u32 want, u32 bound_us)
{
    u32 v = 0, us = 0;

    for (;;) {
        v = rd(pa);
        if (g_stop)
            return false;
        if ((v & mask) == want)
            return true;
        if (us >= bound_us)
            break;
        udelay(10);
        us += 10;
    }
    say("wlan-boot: %s not reached in %u us: 0x%08x\n", what, bound_us, v);
    return false;
}

/* ---- the engine's seams and the SMC client over the image's engine (as wlan_up.c) ---- */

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

u64 smc_msg_read_key(u32 id, u32 key, u32 size)
{
    return 0x10 | ((u64)(id & 15) << 12) | ((u64)(size & 0xFF) << 16) | ((u64)key << 32);
}

u64 smc_msg_rw_key(u32 id, u32 key, u32 wsize, u32 size)
{
    return 0x20 | ((u64)(id & 15) << 12) | ((u64)(size & 0xFF) << 16) | ((u64)(wsize & 0xFF) << 24) | ((u64)key << 32);
}

static struct {
    struct smc_engine *e;
    u64 win;
    s8 eid;
    u8 cid;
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
    if (rc)
        return -1;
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
    if (rc != 1 && !(rc == SMC_ENG_EIO && (reply & 0xff)))
        return -1;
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

/* ---- the windows of apcie0 port 0 ---- */

static struct apcie_t6050_params g_p;
static u64 g_port, g_glue, g_gpio, g_ecam, g_dart, g_i2a; /* g_i2a: the port's INTR2AXI block (0: none in the ADT) */
static u32 g_pin;

static bool windows(void)
{
    struct apcie_prop_ops props;
    u64 len = 0;

    apcie_t6050_params_ops_adt(&props, adt);
    if (apcie_t6050_params_read(&props, &g_p))
        return false;
    /* reg 19: APCIECoreRCGen4::dtRegMapPortIntr2AxiIndex(0) = 0x10 + 6 * port + 3 (the bytes AppleT6050PCIe::start sets) */
    if (io_reg_info(NULL, 19, &g_i2a, &len))
        g_i2a = 0;
    if (io_reg_info(NULL, 0, &g_ecam, &len) || io_reg_info(NULL, 16, &g_port, &len) || io_reg_info(NULL, 18, &g_glue, &len) ||
        io_gpio_reg_info(NULL, 0, &g_gpio, &len) || node_reg("/arm-io/dart-apcie0", 0, &g_dart, &len) || !g_ecam || !g_port ||
        !g_glue || !g_gpio || !g_dart)
        return false;
    if (!g_p.fn_perst.present || g_p.fn_perst.w[1] != APCIE_TAG_GPIO)
        return false;
    g_pin = g_p.fn_perst.w[2];
    return true;
}

static bool link_up(void)
{
    return !g_stop && (rd(g_port + 0x208) & 1);
}

/* the engine's stage-0 line says the gP13 read completed (on, off or unknown); an error line or none (a refused begin) is a failure */
static bool s0_done(const char *buf)
{
    return strstr(buf, "stage0 gp13 on\n") || strstr(buf, "stage0 gp13 off\n") || strstr(buf, "stage0 gp13 unknown\n");
}

/* module power: the bounded engine of wlan up 3 */
static bool power_on(void)
{
    char *buf = malloc(APCIE_BRINGUP_MIN_CAP + 4096);
    struct apcie_smc_io smc = {.send = smc_send_cb, .pop = smc_pop_cb, .key_info_size = smc_key_info_size_cb, .claim = smc_claim_cb,
                               .win_wr32 = smc_win_wr32_cb};
    struct apcie_prop_ops props;
    struct apcie_bringup_io io;
    struct apcie_bringup_res res = {0};
    const char *tail;

    g_smc.e = cpuperf_smc_engine(&g_smc.win);
    if (!buf || !g_smc.e || g_smc.e->dead || !g_smc.win) {
        say("wlan-boot: no live SMC engine or no memory\n");
        free(buf);
        return false;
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
    /* the gP13 read alone (stage 0, read-only) until it completes, bounded (wlan_retry.h), then the whole run, which reads it again; each
     * attempt holds the engine (cpuperf_smc_borrow: the launch helper's guard tick uses it too), the gaps give it back */
    {
        u64 t0 = get_ticks();
        u32 n = 0;
        bool ok = false;

        for (;;) {
            const char *l;
            bool held;

            n++;
            res = (struct apcie_bringup_res){0};
            buf[0] = 0;
            held = cpuperf_smc_borrow(true, 200000);
            if (held && !smc_long_timeout(true)) {
                (void)cpuperf_smc_borrow(false, 0);
                held = false;
            }
            if (held) {
                smc_eng_allow_op(g_smc.e, 0x11);
                apcie_bringup_run(&io, 0, buf, APCIE_BRINGUP_MIN_CAP + 4096, &res);
                ok = s0_done(buf);
                if (ok) {
                    res = (struct apcie_bringup_res){0};
                    apcie_bringup_run(&io, 3, buf, APCIE_BRINGUP_MIN_CAP + 4096, &res);
                }
                (void)smc_long_timeout(false);
                (void)cpuperf_smc_borrow(false, 0);
            }
            if (ok)
                break;
            if (n == 1 || !wlan_retry_again(n, (u32)ticks_to_msecs(get_ticks() - t0))) {
                l = strstr(buf, "gP13");
                l = l ? l : buf;
                while (l > buf && l[-1] != '\n')
                    l--;
                say("wlan-boot: gP13 read attempt %u failed at +%lu ms (%s): %.*s\n", n, ticks_to_msecs(get_ticks() - t0),
                    held ? "engine held" : "engine busy", (int)(strchr(l, '\n') ? strchr(l, '\n') - l : (long)strlen(l)), l);
            }
            if (!wlan_retry_again(n, (u32)ticks_to_msecs(get_ticks() - t0)))
                break;
            for (u64 w = get_ticks(); ticks_to_msecs(get_ticks() - w) < WLAN_RETRY_GAP_MS;)
                udelay(1000);
        }
        say("wlan-boot: gP13 read: %u attempt(s), %lu ms, %s\n", n, ticks_to_msecs(get_ticks() - t0), ok ? "done" : "gave up");
    }
    /* the engine's last two lines: its stage-3 result */
    tail = buf + strlen(buf);
    for (int k = 0; k < 3 && tail > buf; k++)
        for (tail--; tail > buf && tail[-1] != '\n'; tail--)
            ;
    say("%s", tail);
    free(buf);
    say("wlan-boot: power status %d stage %u pwr %u\n", res.status, res.stage, res.pwr);
    return res.status == 0 && res.pwr;
}

/* ---- the port (wlan up's `wlan port` / `wlan reenum`) ---- */

struct tun_ctx {
    u64 base;
};

static u32 tun_rd(void *ctx, u32 off)
{
    return rd(((struct tun_ctx *)ctx)->base + off);
}

static void tun_wr(void *ctx, u32 off, u32 val)
{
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

    if (!g_stop && blob)
        (void)apcie_tun_apply(blob, len, window, &ops, &r);
}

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

static bool port_up(bool again)
{
    static const struct {
        u16 off;
        u32 val;
    } rows_a[] = {{0x088, 0x110}, {0x100, 0xffffffff}, {0x148, 0xffffffff}, {0x210, 0xffffffff}, {0x080, 0},          {0x084, 0},
                  {0x104, 0xfffffff0}, {0x124, 0x100}, {0x16c, 0},          {0x13c, 0},          {0x800, 0x00100100}, {0x808, 0x001001ff},
                  {0x82c, 0x00010000}},
      rows_b[] = {{0x130, 0x03020000}, {0x140, 0x10}, {0x144, 0x00253770}, {0x21c, 0}, {0x834, 0}, {0x83c, 0}};
    u64 P = g_port, G = g_glue, E = g_ecam, pinw = g_gpio + (u64)g_pin * 4;
    u32 cap, v, ms;

    if (again) {
        /* AppleEmbeddedPCIEPort::disableRootPort: PME_Turn_Off, its ack, L2, then the endpoint reset and LTSSM off (run wlan2-e2) */
        wr(P + 0x88, 0x11);
        (void)poll("pme_to ack", P + 0x88, 1, 0, 20000);
        (void)poll("l2 entry", P + 0x208, 0x40, 0x40, 50000);
        rmw(pinw, 0, 1);
        rmw(P + 0x80, 0, 1);
        mdelay(5);
    }
    for (u32 i = 0; i < sizeof rows_a / sizeof rows_a[0]; i++)
        wr(P + rows_a[i].off, rows_a[i].val);
    for (u32 i = 0; i < 64; i++)
        wr(P + 0x3000 + 4 * i, 0);
    for (u32 i = 0; i < 256; i++)
        wr(P + 0x3800 + 4 * i, 0);
    for (u32 i = 0; i < sizeof rows_b / sizeof rows_b[0]; i++)
        wr(P + rows_b[i].off, rows_b[i].val);
    tunables("apcie-config-tunables", P, 0x8000);
    rmw(P + 0x800, 1, 0);
    mdelay(1);
    rmw(P + 0x82c, 1, 0);
    mdelay(1);
    rmw(P + 0x82c, 0, 0x10000);
    if (!poll("port ready", P + 0x804, 1, 1, 250000))
        return false;
    rmw(P + 0x800, 0, 0x100);
    (void)poll("linksts busy clear", P + 0x208, 4, 0, 50000);
    v = rd(E);
    if (g_stop || v == 0xffffffff || v == 0) {
        say("wlan-boot: root port configuration space does not answer (0x%08x)\n", v);
        return false;
    }
    cap = rp_pcie_cap();
    rmw(E + 0x8bc, 1, 0);
    tunables("pcie-rc-tunables", E, 0x1000);
    rmw(E + 0x890, 0, 0x03000000);
    tunables("pcie-rc-gen3-shadow-tunables", E, 0x1000);
    rmw(E + 0x890, 0x01000000, 0x02000000);
    tunables("pcie-rc-gen4-shadow-tunables", E, 0x1000);
    rmw(E + 0x890, 0, 0x03000000);
    tunables("pcie-rc-gen5-shadow-tunables", E, 0x1000);
    rmw(E + 0x194, 1, 0);
    if (cap && g_p.max_link_speed >= 1 && g_p.max_link_speed <= 5)
        wr(E + cap + 0x30, (rd(E + cap + 0x30) & 0x0000fff0) | g_p.max_link_speed);
    rmw(E + 0x8bc, 0, 1);
    /* AppleT6050PCIe enablePortHardware: after the RC init, INTR2AXI +0x80 = 1 (vtable 0xce8, the _writeIntr2AxiReg slot; m1n1's t602x
     * path writes the same); the port's interrupts and MSIs reach the AIC through this block */
    if (g_i2a) {
        u32 b = rd(g_i2a + 0x80);

        wr(g_i2a + 0x80, 1);
        say("wlan-boot: intr2axi 0x%lx +0x80 0x%08x -> 0x%08x\n", g_i2a, b, rd(g_i2a + 0x80));
    }
    rmw(E + 0x80, 0x400, 0);
    if (g_p.max_link_speed >= 2)
        rmw(E + 0x80c, 0x20000, 0);
    rmw(G, 1, 0);
    if (!poll("refclk0 ack", G, 4, 4, 50000))
        return false;
    rmw(G, 2, 0);
    if (!poll("refclk1 ack", G, 8, 8, 50000))
        return false;
    rmw(G, 0, 0x10);
    udelay(1);
    rmw(G, 0x200, 0);
    rmw(G, 0x400, 0);
    udelay(g_p.t_refclk_to_perst_us ? g_p.t_refclk_to_perst_us : 100);
    rmw(pinw, 1, 0);
    rmw(P + 0x80, 1, 0);
    for (ms = 0; !g_stop && !(rd(P + 0x208) & 1) && ms < 1000; ms++)
        mdelay(1);
    v = cap ? rd(E + cap + 0x10) : 0;
    say("wlan-boot: link %s after %u ms, root lnkctl/sta 0x%08x\n", link_up() ? "up" : "DOWN", ms, v);
    return link_up();
}

/* bus numbers, the root port's memory window (PCI 0x82000000..0x84ffffff), BAR0/BAR4 of the control (or boot ROM) function */
#ifdef WLAN_REENUM_RETRY
/* a function's id, all ones when nobody answers: guarded, and a fault here stops nothing (rd() would end the bring-up, or not be guarded at all inside the hypercall) */
static u32 id_rd(u64 F)
{
    u64 v = 0, esr = 0;

    return io_rd(NULL, F, 4, &v, &esr) ? ~0u : (u32)v;
}
/* what the step needed in this boot, for the one line on the console (reenum_report) */
static u32 g_id_wait;                 /* the longest wait for an id, ms */
static u32 g_reenum_bad, g_reenum_ms; /* tries that failed; from the first one's start to the end of the last, ms */
static bool g_reenum_ran;
/* wlan_retry.h: the function's id as soon as it is `want` (0: any function of the module), at most WLAN_ID_WAIT_MS later; what the last read said */
static u32 fn_id(u64 F, u32 want)
{
    u32 id = id_rd(F), ms = 0;

    for (; !wlan_id_ready(id, want) && ms < WLAN_ID_WAIT_MS && link_up(); ms++) {
        mdelay(1);
        id = id_rd(F);
    }
    if (ms)
        say("wlan-boot: function id 0x%08x %u ms after the first look (wanted 0x%08x)\n", id, ms, want);
    if (ms > g_id_wait)
        g_id_wait = ms;
    return id;
}
#endif

static bool bus_and_bars(void)
{
    u64 E = g_ecam, F = g_ecam + 0x100000;
    u32 id;

    if ((rd(E + 0x18) & 0xffff00) != 0x010100)
        wr(E + 0x18, (rd(E + 0x18) & 0xff000000) | 0x00010100);
#ifdef WLAN_REENUM_RETRY
    id = fn_id(F, 0);
#else
    id = rd(F);
#endif
    if (g_stop || (id & 0xffff) != 0x106b) {
        say("wlan-boot: 01:00.0 id 0x%08x is not the module\n", id);
        return false;
    }
    wr(E + 0x20, 0x84f08200);
    wr(E + 0x24, 0x0000fff0);
    wr(E + 0x04, (rd(E + 0x04) & 0xffff) | 0x6);
    wr(F + 0x04, rd(F + 0x04) & 0xfff8);
    wr(F + 0x10, BAR0_CTL);
    wr(F + 0x14, 0);
    wr(F + 0x20, BAR4_CTL);
    wr(F + 0x24, 0);
    wr(F + 0x04, (rd(F + 0x04) & 0xffff) | 0x2);
    say("wlan-boot: 01:00.0 id 0x%08x bar0 0x%08x\n", id, rd(F + 0x10));
    return !g_stop && rd(F + 0x10) == (BAR0_CTL | 0xc);
}

/* ---- the held block and the two tables ---- */

static u8 *H(u64 off)
{
    return g_held + off;
}

static u64 HP(u64 off)
{
    return (u64)(uintptr_t)g_held + off;
}

int wlan_boot_reserve(u64 win_base, u64 win_size)
{
    struct wlan_dart_range c[WLAN_PLAN_CTL_N], b[WLAN_PLAN_BT_MAX];
    int err = 0;
    u32 nc, nb;
    u64 cbytes, bytes;

    if (g_held)
        return 0; /* once per boot: a re-prepare keeps the block (the window does not move) */
    if (win_base < WLAN_BOOT_DMA_OFFSET || win_base - WLAN_BOOT_DMA_OFFSET < WLAN_BOOT_IOVA_RSVD + WLAN_BOOT_IOVA_RSVD_SIZE ||
        win_base + win_size - WLAN_BOOT_DMA_OFFSET > 1ULL << 40) {
        printf("wlan-boot: window [%lx, +%lx) does not fit the module's 40-bit addresses: off\n", win_base, win_size);
        return 0;
    }
    /* the sizes: g_held is still NULL, so HP() gives the 16 KiB-aligned offsets, which is all wlan_dart_bytes looks at besides the IOVAs */
    nb = wlan_plan_bt(b, 0, win_base, win_size, S3_SUPER);
    if (FN1)
        nb = wlan_plan_fn1(b, nb, 0);
    bytes = wlan_dart_bytes(b, nb, &err);
    nc = wlan_plan_ctl(c, 0);
    cbytes = wlan_dart_bytes(c, nc, &err);
    if (!bytes || !cbytes || cbytes > H_IMG_TBL) {
        printf("wlan-boot: table plan refused (%d): off\n", err);
        return 0;
    }
    bytes = wlan_plan_bt_bytes(bytes, S3_TRAP || S3_ZALIAS);
    g_held_size = wlan_plan_held_size(bytes, S3_TRAP || S3_ZALIAS);
    if (FN1) {
        g_wwc_off = g_held_size;
        g_held_size += H_WWC_MAX;
    }
    g_fw_off = g_held_size;
    g_held_size += FW_COPY_SIZE;
    g_held = memalign(BLOCK, g_held_size);
    g_log = malloc(sizeof(*g_log) + LOG_CAP + POLL_CAP);
    if (!g_held || !g_log) {
        printf("wlan-boot: no memory for the held block (%lu bytes): off\n", g_held_size);
        free(g_held);
        free(g_log);
        g_held = NULL;
        g_log = NULL;
        return 0;
    }
    memset(g_log, 0, sizeof(*g_log));
    g_log->magic = WLAN_BOOT_LOG_MAGIC;
    g_log->cap = LOG_CAP;
    g_log->poll_cap = POLL_CAP;
    g_snap = malloc(TBL_MAX * USBPT_DART_PAGE); /* the diagnostics are optional: without it the poll checks no table */
    memset(g_held, 0, H_BT_TBL);
    g_bt_tbl_bytes = bytes;
    g_win_base = win_base;
    g_win_size = win_size;
    g_state = WLAN_BOOT_ST_RESERVED;
    printf("wlan-boot: held block [%lx, +%lx), stream 3 table %lu bytes\n", HP(0), g_held_size, bytes);
    return 0;
}

bool wlan_boot_held_range(u64 *base, u64 *size)
{
    *base = HP(0);
    *size = g_held_size;
    return g_held != NULL;
}

/* WLAN_S3_TRAP=1: the scratch pages get their marker and the stream 3 table gets its catch-all (wlan_dart_trap) */
static int s3_trap(const struct wlan_dart_range *b, u32 nb)
{
    u64 used = wlan_dart_bytes(b, nb, NULL);
    struct wlan_dart_trap t = {HP(wlan_plan_scratch_off(g_bt_tbl_bytes, 0)), HP(wlan_plan_scratch_off(g_bt_tbl_bytes, 1)), true};
    u64 plan = used;
    int rc;

    for (u32 k = 0; k < WLAN_TRAP_CLASSES; k++) {
        g_scratch[k] = (u32 *)H(wlan_plan_scratch_off(g_bt_tbl_bytes, k));
        wlan_trap_fill(g_scratch[k], k);
    }
    rc = wlan_dart_trap(H(H_BT_TBL), g_bt_tbl_bytes, HP(H_BT_TBL), &used, &t);
    if (!rc)
        say("wlan-boot: stream 3 catch-all: table %lu + %lu bytes of %lu; scratch pages 0x%lx (IOVA below 1 GiB) and 0x%lx (the rest of 40 bits)\n", plan,
            used - plan, g_bt_tbl_bytes, t.low_pa, t.far_pa);
    return rc;
}

/* WLAN_S3_ZALIAS=1 (bt9): the unmapped pages of the EL2-reserved IOVA gigabyte map to one zero page (scratch page 0 of the held block); everything else stays unmapped */
static int s3_zalias(const struct wlan_dart_range *b, u32 nb)
{
    u64 used = wlan_dart_bytes(b, nb, NULL), z = wlan_plan_scratch_off(g_bt_tbl_bytes, 0);
    int rc;

    g_scratch[0] = (u32 *)H(z);
    memset(g_scratch[0], 0, USBPT_DART_PAGE);
    rc = wlan_dart_alias(H(H_BT_TBL), g_bt_tbl_bytes, HP(H_BT_TBL), &used, WLAN_BOOT_IOVA_RSVD, WLAN_BOOT_IOVA_RSVD_SIZE, HP(z));
    if (!rc)
        say("wlan-boot: stream 3 zero alias: unmapped pages of [0x%lx, +0x%lx) -> zero page 0x%lx; everything else stays unmapped\n", (u64)WLAN_BOOT_IOVA_RSVD,
            (u64)WLAN_BOOT_IOVA_RSVD_SIZE, HP(z));
    return rc;
}

static bool tables(void)
{
    struct wlan_dart_range c[WLAN_PLAN_CTL_N], b[WLAN_PLAN_BT_MAX];
    u32 nc = wlan_plan_ctl(c, HP(0)), nb = wlan_plan_bt(b, HP(0), g_win_base, g_win_size, S3_SUPER);
    int rc;

    if (FN1)
        nb = wlan_plan_fn1(b, nb, HP(g_wwc_off));

    rc = wlan_dart_build(c, nc, H(H_CTL_TBL), H_IMG_TBL, HP(H_CTL_TBL));
    if (!rc)
        rc = wlan_dart_build(b, nb, H(H_BT_TBL), g_bt_tbl_bytes, HP(H_BT_TBL));
    if (!rc && S3_TRAP)
        rc = s3_trap(b, nb);
    if (!rc && S3_ZALIAS)
        rc = s3_zalias(b, nb);
    if (rc) {
        say("wlan-boot: table build %d\n", rc);
        return false;
    }
    memset(H(H_CTL_MSI), 0xa5, 0x4000);
    dc_civac_range(g_held, g_held_size);
    sysop("dsb sy");
    return true;
}

static void publish(volatile struct dbg_mbox *mb)
{
    if (mb && g_log)
        mb->wlan_log = (u64)(uintptr_t)g_log;
}

/* ---- MSI (wlan_msi.h): the port's capture to the AIC, the guest's GICv2m frame ---- */

static const struct wlan_msi_frame g_frame = {WLAN_BOOT_MSI_FRAME_IPA, WLAN_BOOT_MSI_SPI_BASE, WLAN_BOOT_MSI_SPI_COUNT};
static u64 g_msi_db;      /* ADT apcie0 msi-address: the port captures memory writes to it as MSIs */
static u32 g_msi_vec;     /* ADT apcie0 msi-vector-offset: AIC vector of port MSI map entry 0 (port 0's block starts at entry 0) */
static bool g_msi_ok;     /* both read, the AIC covers the vector: the capability is shown */
static u32 g_msi_spi;     /* the SPI the guest programmed, 0 while the route is off; the IRQ paths read it without the lock */
static u32 g_msi_spi1;    /* WLAN_FN1: the same for the Wi-Fi function. The port's interrupt does not say which function sent: both SPIs are raised */
static u32 g_msi_fwd, g_msi_foreign, g_msi_setspi;
/* How the function's MSI reaches the AIC on this machine (runs bt12-msi1..3): the port takes the device's write to the doorbell and checks its data against the
 * map (a cleared map entry sets INTSTAT bit 19, "MSI bad data"; a valid one sets nothing), but a valid MSI raises no AIC vector: not 0x720 + target, not any
 * other vector of either die bank (every masked vector with a low line was opened in turn), with INTR2AXI +0x80 written (it reads back 0, +0x84 reads 1 and
 * takes no write) and with every AXI2AF tunable applied. The AIC, EL2 and guest half works (a software-set vector 0x720 gave 142 forwards and 47 ISRs).
 * So the MSI is delivered through the port's own interrupt, whose line does reach the AIC: map entry 0 stays cleared, cause 19 is unmasked in the port's
 * mask (0x104, a 0 bit enables), and every MSI of the function is then the port's AIC interrupt (ADT apcie0 interrupts[port]); EL2 clears the cause
 * (write 1) and raises the guest's SPI. One cause for every function behind the port and every vector: the guest's handler looks at its rings anyway. */
#define PORT_INTSTAT 0x100u
#define PORT_INTMSK 0x104u
#define PORT_INT_MSI_BAD_DATA 0x00080000u
static u32 g_msi_pirq;    /* AIC vector of the port's interrupt, 0: not in the ADT (then only the vector path is armed) */
static u32 g_msi_spurious, g_msi_other;
/* WLAN_MSI_REAL=1: the per-vector path (wlan_msi.h). The functions get blocks of port 0's pool (ADT pci-bridge0 msi-vector-base 0, #msi-vectors 0x20): Bluetooth
 * pool index 0 (its device data 0, one message), Wi-Fi 16..31 (device data 16, sixteen messages), the table entries of both blocks valid, AIC vectors
 * msi-vector-offset + index unmasked while the guest's route is on. The cause-19 path above stays armed in such a build: an MSI whose data has no valid entry
 * (and every MSI, should the valid path be dead again) still arrives as the port's interrupt and raises both SPIs. Without the flag nothing changes. */
#ifdef WLAN_MSI_REAL
#define MSI_REAL true
#else
#define MSI_REAL false
#endif
#define MSI_POOL 32u
#define MSI_BT_POOL 0u
#define MSI_WIFI_POOL 16u
#define MSI_WIFI_N 16u
static u32 g_msi_vfwd[2]; /* forwards that came by a function's own AIC vector: Bluetooth, Wi-Fi */
static struct wlan_vcfg g_vcfg1; /* the Wi-Fi function's emulated configuration space (below) */
#ifdef WLAN_FN1_RESET
static bool fn1_shut(void); /* below: nothing touches the Wi-Fi function now but its reset */
#define F1_SHOWN(a) (fn1_shut() ? 0 : rd(a))
#else
#define F1_SHOWN(a) rd(a)
#endif
static u32 g_msi_gc1 = 1; /* messages the guest enabled on the Wi-Fi function (a power of two): device message n is its message n mod this */
/* the bring-up check (wlan_msi.h): which delivery the table entries select now. Its own lock: the IRQ paths of any core and the tick change it */
static struct wlan_msi_trial g_trial;
static DECLARE_SPINLOCK(g_trial_lock);

/* the table entries of the port's block: the two functions' blocks valid, or every entry cleared (then every MSI is the port's cause 19) */
static void msi_entries(bool valid)
{
    for (u32 i = 0; i < MSI_POOL; i++)
        write32(g_port + 0x3800 + 4 * i, valid && (i == MSI_BT_POOL || (i >= MSI_WIFI_POOL && i < MSI_WIFI_POOL + MSI_WIFI_N)) ? wlan_msi_map_entry(i) : 0);
}

/* the entries as the check has them now (a port that comes up again starts from cleared entries) */
static void msi_map(void)
{
    spin_lock(&g_trial_lock);
    msi_entries(MSI_REAL && wlan_msi_trial_valid(&g_trial));
    spin_unlock(&g_trial_lock);
}

/* an MSI arrived by the port's cause (vector false) or by an AIC vector of the pool; tick: neither, time passed. From the IRQ paths and the poll's tick */
enum { TRIAL_CAUSE, TRIAL_VECTOR, TRIAL_TICK };
static void msi_trial(int what)
{
    u64 now = ticks_to_msecs(get_ticks());
    int act;

    if (!MSI_REAL || __atomic_load_n(&g_trial.state, __ATOMIC_RELAXED) == WLAN_MSI_T_OFF ||
        (what != TRIAL_CAUSE && __atomic_load_n(&g_trial.state, __ATOMIC_RELAXED) == WLAN_MSI_T_OK))
        return;
    spin_lock(&g_trial_lock);
    act = what == TRIAL_CAUSE ? wlan_msi_trial_cause(&g_trial, now) : what == TRIAL_VECTOR ? wlan_msi_trial_vector(&g_trial, now) : wlan_msi_trial_tick(&g_trial, now);
    if (act != WLAN_MSI_ACT_NONE)
        msi_entries(act == WLAN_MSI_ACT_VALID);
    spin_unlock(&g_trial_lock);
}

/* The validated MSI leaves the port as a bus write of its INTR2AXI block toward the AIC, and that master sits behind dart-apcie0 on the first bypass stream
 * (ADT apcie0 `first-bypass-sid` 0x10, dart-apcie0 `bypass-16`; no function is ever given it: RID2SID holds SIDs 1..3). The DART's TCR resets to 1 (translate,
 * no table) for every stream, so the write was dropped there without an error word and no AIC vector rose. Run msi-a1, live: with the table entries valid,
 * TCR[0x10] = 0 lets every MSI of both functions raise AIC 0x720 + target; TCR[0x10] = 1 stops them again; TCR[0x12] and the stream-enable bits of 16 / 18
 * make no difference; the bypass bits 1 and 2 of Linux' t8110 layout do not exist here (a write of 6 reads back 0). macOS sets this through pmap_iommu. */
static u32 g_msi_bsid; /* ADT apcie0 first-bypass-sid, 0: not there (the vector path is then not armed) */

static void msi_dart_bypass(void)
{
    static bool checked;
    u32 b, a;

    if (!MSI_REAL || !g_msi_bsid)
        return; /* the check stays OFF (zero): the port-interrupt delivery */
    b = rd(g_dart + 0x1000 + 4 * g_msi_bsid);
#ifdef WLAN_MSI_TEST_DEAD
    /* diagnostic: the stream is left as found and the register check is told it passed, so the vectors are dead and the traffic half of the check has to
     * find that out and fall back (run msi-c2) */
    a = 0;
#else
    if (b)
        wr(g_dart + 0x1000 + 4 * g_msi_bsid, 0);
    a = rd(g_dart + 0x1000 + 4 * g_msi_bsid);
    /* A write the closed stream dropped is latched as this DART's exception of the stream (hardware version 0x204: bit SID of the bitmap at 0x4000, detail at
     * 0x8000 + 0x40 * SID; the 0x100 / 0x170 words of older DARTs stay 0) and holds the DART's interrupt 0x5f4 asserted. Run msi-c2: bitmap 0x00010000,
     * detail 0x100 0x31000, address 0x2_80188000; a write of the bit clears it and the line. Cleared here once the stream is open, so 0x5f4 means a new fault. */
    if (!a && (rd(g_dart + 0x4000 + 4 * (g_msi_bsid / 32)) & (1u << (g_msi_bsid % 32)))) {
        wr(g_dart + 0x4000 + 4 * (g_msi_bsid / 32), 1u << (g_msi_bsid % 32));
        say("wlan-boot: msi: dart exception of stream 0x%x cleared (0x%08x now)\n", g_msi_bsid, rd(g_dart + 0x4000 + 4 * (g_msi_bsid / 32)));
    }
#endif
    if (b || !checked)
        say("wlan-boot: msi: dart tcr[0x%x] 0x%08x -> 0x%08x (untranslated: the INTR2AXI stream)%s\n", g_msi_bsid, b, a,
            a ? ": did not take, the port-interrupt delivery stays" : "");
    if (!checked) { /* the register half of the bring-up check; the traffic half is msi_trial */
        checked = true;
        spin_lock(&g_trial_lock);
        wlan_msi_trial_init(&g_trial, a == 0);
        spin_unlock(&g_trial_lock);
    } else if (a) {
        spin_lock(&g_trial_lock);
        wlan_msi_trial_init(&g_trial, false);
        spin_unlock(&g_trial_lock);
    }
}

static void msi_vec_mask(u32 first, u32 n, bool mask)
{
    for (u32 i = first; MSI_REAL && i < first + n; i++)
        mask ? aic_mask_irq(g_msi_vec + i) : aic_unmask_irq(g_msi_vec + i);
}

/* the counters into the log header the debug core's `wlanpt` reads (cleaned to PoC: the reader is another core) */
static void msi_log(void)
{
    if (!g_log)
        return;
    g_log->msi_spi = __atomic_load_n(&g_msi_spi, __ATOMIC_RELAXED);
    g_log->msi_fwd = __atomic_load_n(&g_msi_fwd, __ATOMIC_RELAXED);
    g_log->msi_foreign = __atomic_load_n(&g_msi_foreign, __ATOMIC_RELAXED);
    g_log->msi_setspi = g_msi_setspi;
    g_log->msi_spurious = __atomic_load_n(&g_msi_spurious, __ATOMIC_RELAXED);
    g_log->msi_other = __atomic_load_n(&g_msi_other, __ATOMIC_RELAXED);
    g_log->msi_vfwd[0] = __atomic_load_n(&g_msi_vfwd[0], __ATOMIC_RELAXED);
    g_log->msi_vfwd[1] = __atomic_load_n(&g_msi_vfwd[1], __ATOMIC_RELAXED);
    g_log->msi_trial = __atomic_load_n(&g_trial.state, __ATOMIC_RELAXED) | __atomic_load_n(&g_trial.strikes, __ATOMIC_RELAXED) << 8 |
                       __atomic_load_n(&g_trial.trials, __ATOMIC_RELAXED) << 16;
    dc_civac_range(g_log, sizeof(*g_log));
}

static void msi_adt(void)
{
    int node = adt_path_offset(adt, APCIE_NODE_RC);
    u32 l = 0;
    const void *a = node < 0 ? NULL : adt_getprop(adt, node, "msi-address", &l);
    u32 la = l;
    const void *v = node < 0 ? NULL : adt_getprop(adt, node, "msi-vector-offset", &l);

    if (!a || la < 8 || !v || l < 4 || !aic) {
        say("wlan-boot: msi: no msi-address / msi-vector-offset in the ADT or no AIC: MSI stays hidden\n");
        return;
    }
    memcpy(&g_msi_db, a, 8);
    memcpy(&g_msi_vec, v, 4);
    v = adt_getprop(adt, node, "interrupts", &l);
    if (v && l >= 4)
        memcpy(&g_msi_pirq, v, 4); /* port 0's interrupt is the first */
    if (g_msi_pirq >= aic->max_irq)
        g_msi_pirq = 0;
    v = adt_getprop(adt, node, "first-bypass-sid", &l);
    if (v && l >= 4)
        memcpy(&g_msi_bsid, v, 4);
    if (g_msi_bsid < 4 || g_msi_bsid >= 0x100) /* never a function's stream */
        g_msi_bsid = 0;
    g_msi_ok = g_msi_db && g_msi_vec < aic->max_irq && (!MSI_REAL || MSI_POOL <= aic->max_irq - g_msi_vec) && !(g_msi_db & 0xf) && g_msi_pirq;
    say("wlan-boot: msi: doorbell 0x%lx aic vector 0x%x port interrupt 0x%x, guest frame 0x%lx spi %u+%u: %s\n", g_msi_db, g_msi_vec, g_msi_pirq,
        g_frame.base, g_frame.spi_base, g_frame.spi_count, g_msi_ok ? "shown" : "hidden");
}

/* the guest changed its MSI programming (g_lock held): route on to the SPI it named, or off. The device's own MSI is off while it changes. */
/* the port's half of the delivery, shared by both functions (g_lock held). On: APCIECoreRCGen4Port::configMSIRange's registers (0x124 enable, 0x16c/0x170 the
 * doorbell) with the map entries cleared on purpose, so every MSI is the port's "bad data" cause (see g_msi_pirq), and that cause unmasked. Off: both vectors and
 * the cause masked. */
static void msi_port(bool on)
{
    static bool is_on;

    if (on && is_on)
        return; /* the other function runs on it: its pending cause is not cleared */
    is_on = on;
    if (!on) {
        aic_mask_irq(g_msi_vec);
        msi_vec_mask(0, MSI_POOL, true);
        if (g_msi_pirq) {
            aic_mask_irq(g_msi_pirq);
            wr(g_port + PORT_INTMSK, rd(g_port + PORT_INTMSK) | PORT_INT_MSI_BAD_DATA);
        }
        return;
    }
    wr(g_port + 0x16c, (u32)g_msi_db & 0xfffffff0u);
    wr(g_port + 0x170, (u32)(g_msi_db >> 32) & 0x3ffu);
    msi_dart_bypass();
    msi_map();
    wr(g_port + 0x124, 1);
    wr(g_port + PORT_INTSTAT, PORT_INT_MSI_BAD_DATA);
    wr(g_port + PORT_INTMSK, rd(g_port + PORT_INTMSK) & ~PORT_INT_MSI_BAD_DATA);
}


static void msi_program(bool en, u64 addr, u16 data)
{
    u64 F2 = g_ecam + 0x102000;
    u32 spi = g_msi_ok ? wlan_msi_route(&g_frame, en, addr, data) : 0;

    wr(F2 + 0x50, rd(F2 + 0x50) & ~0x00710000u); /* MSI enable and multiple message enable off */
    __atomic_store_n(&g_msi_spi, 0, __ATOMIC_RELEASE);
#ifdef WLAN_MSI_PROBE
    if (spi) {
        /* diagnostic (bt12): the function's MSI is a DMA write into the held MSI page (stream 3 maps it with WLAN_S3_SUPER), as the EL2 probe had it; the port's capture
         * stays off. The poll counts the writes and raises the guest's SPI for each one it sees (msi_probe_poll): how often the firmware sends, apart from the port. */
        wr(F2 + 0x54, (u32)IO_CTL_MSI + 0x40);
        wr(F2 + 0x58, 0);
        wr(F2 + 0x5c, 0x4d52);
        __atomic_store_n(&g_msi_spi, spi, __ATOMIC_RELEASE);
        wr(F2 + 0x50, rd(F2 + 0x50) | 0x00010000u);
        say("wlan-boot: msi PROBE on: device msi 0x%08x addr 0x%08x:%08x data 0x%x into the held page, spi %u by the poll\n", rd(F2 + 0x50), rd(F2 + 0x58),
            rd(F2 + 0x54), rd(F2 + 0x5c), spi);
        msi_log();
        return;
    }
#endif
    if (!spi) {
        if (!__atomic_load_n(&g_msi_spi1, __ATOMIC_ACQUIRE))
            msi_port(false);
        say("wlan-boot: msi off (guest en %u addr 0x%lx data 0x%x)\n", en, addr, data);
        msi_log();
        return;
    }
    msi_port(true);
    wr(F2 + 0x54, (u32)g_msi_db);
    wr(F2 + 0x58, (u32)(g_msi_db >> 32));
    wr(F2 + 0x5c, 0);
    __atomic_store_n(&g_msi_spi, spi, __ATOMIC_RELEASE);
    el2_vgic_aic_enable();
    aic_unmask_irq(g_msi_vec);
    aic_unmask_irq(g_msi_pirq);
    wr(F2 + 0x50, rd(F2 + 0x50) | 0x00010000u);
    say("wlan-boot: msi on: guest addr 0x%lx data %u -> spi %u; device msi 0x%08x addr 0x%08x:%08x data 0x%x, port 0x124=0x%x map0=0x%08x mask 0x%08x, by the port interrupt 0x%x\n",
        addr, data, spi, rd(F2 + 0x50), rd(F2 + 0x58), rd(F2 + 0x54), rd(F2 + 0x5c), rd(g_port + 0x124), rd(g_port + 0x3800), rd(g_port + PORT_INTMSK), g_msi_pirq);
    msi_log();
}

/* WLAN_FN1: the Wi-Fi function's MSI (g_lock held), the same delivery. The firmware names vectors 0..9 in its ring messages (main, control, data-tx, data-rx), so the
 * real capability has up to 16 messages (fn1_up enables it once and it is never turned off: the firmware asserts without it): vector n arrives at the doorbell as
 * data n, and every one of them is the port's cause (no map entry is valid). The guest sees one message; its enable bit only turns the forwarding on and off. */
static void msi_program1(bool en, u64 addr, u16 data)
{
    u64 F1 = g_ecam + 0x101000;
    u32 c = g_fn1_msi, mme = (g_vcfg1.msi_ctrl >> 4) & 7, spi = g_msi_ok && c ? wlan_msi_route_n(&g_frame, en, addr, data, mme) : 0;

    if (!c)
        return;
    __atomic_store_n(&g_msi_spi1, 0, __ATOMIC_RELEASE); /* off while the count changes */
    __atomic_store_n(&g_msi_gc1, spi ? 1u << mme : 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_msi_spi1, spi, __ATOMIC_RELEASE);
    if (!spi) {
        msi_vec_mask(MSI_WIFI_POOL, MSI_WIFI_N, true);
        if (!__atomic_load_n(&g_msi_spi, __ATOMIC_ACQUIRE))
            msi_port(false);
        say("wlan-boot: wifi msi off (guest en %u addr 0x%lx data 0x%x); device msi 0x%08x stays\n", en, addr, data, F1_SHOWN(F1 + c));
        return;
    }
    msi_port(true);
    el2_vgic_aic_enable();
    aic_unmask_irq(g_msi_vec);
    msi_vec_mask(MSI_WIFI_POOL, MSI_WIFI_N, false);
    aic_unmask_irq(g_msi_pirq);
    say("wlan-boot: wifi msi on: guest addr 0x%lx data %u, %u message(s) -> spi %u..; device msi 0x%08x addr 0x%08x, port mask 0x%08x\n", addr, data, 1u << mme,
        spi, F1_SHOWN(F1 + c), F1_SHOWN(F1 + c + 4), rd(g_port + PORT_INTMSK));
}

#ifdef WLAN_MSI_PROBE
static __attribute__((format(printf, 2, 3))) void pol(u32 keep, const char *fmt, ...);
/* the poll (g_lock held): a word of the held MSI page that is no longer the marker is one or more MSIs of the function since the last look */
static void msi_probe_poll(u64 ms)
{
    volatile u32 *w = (volatile u32 *)((u8 *)H(H_CTL_MSI) + 0x40);
    u32 spi = __atomic_load_n(&g_msi_spi, __ATOMIC_ACQUIRE), v, n;

    if (!spi)
        return;
    dc_civac_range((void *)w, 4);
    v = *w;
    if (v == 0xa5a5a5a5u)
        return;
    *w = 0xa5a5a5a5u;
    dc_civac_range((void *)w, 4);
    n = __atomic_add_fetch(&g_msi_foreign, 1, __ATOMIC_RELAXED); /* `wlanpt` shows it as foreign */
    if (n <= 8 || n % 256 == 0)
        pol(0, "+%lu ms: msi PROBE: write %u seen, value 0x%08x\n", ms, n, v);
    el2_vgic_spi_pulse_now(spi);
    __atomic_fetch_add(&g_msi_fwd, 1, __ATOMIC_RELAXED);
    msi_log();
}
#endif

/* the debug core's `wlanpt`: the AIC's view of the MSI vector and the port's MSI registers, read-only, now */
int wlan_boot_msi_diag(char *out, int cap)
{
    u32 v = g_msi_vec, w, b;
    u64 cfg;

    if (!aic || !g_msi_ok || !g_port)
        return snprintf(out, cap, "wlanpt: msi diag off\n");
    w = v >> 5;
    b = 1u << (v & 31);
    cfg = aic->base + aic->regs.config;
    return snprintf(out, cap,
                    "wlanpt: aic vec 0x%x irq_cfg 0x%08x hw %u masked %u sw %u; port 0x124 0x%08x 0x16c 0x%08x 0x170 0x%08x map0 0x%08x int 0x%08x; "
                    "ram at iova 0xfffff000 0x%08x\n",
                    v, read32(cfg + 4 * v), !!(read32(aic->base + aic->regs.mask_clr + 4 * (aic->max_irq >> 5) + 4 * w) & b),
                    !!(read32(aic->base + aic->regs.mask_set + 4 * w) & b), !!(read32(aic->base + aic->regs.sw_set + 4 * w) & b),
                    read32(g_port + 0x124), read32(g_port + 0x16c), read32(g_port + 0x170), read32(g_port + 0x3800), read32(g_port + 0x100),
                    read32(WLAN_BOOT_DMA_OFFSET + 0xfffff000ull));
}

bool wlan_boot_irq_event(u32 ev)
{
    u32 spi = __atomic_load_n(&g_msi_spi, __ATOMIC_ACQUIRE), spi1 = __atomic_load_n(&g_msi_spi1, __ATOMIC_ACQUIRE);

    if ((spi || spi1) && g_msi_pirq && wlan_msi_event_is(ev, g_msi_pirq, aic->max_irq)) {
        /* the port's interrupt (a level; the event read masked the vector): the MSI cause is cleared first, so one that arrives after it raises the line again */
        u32 st = read32(g_port + PORT_INTSTAT), other = st & ~read32(g_port + PORT_INTMSK) & ~PORT_INT_MSI_BAD_DATA;

        if (st & PORT_INT_MSI_BAD_DATA) {
            write32(g_port + PORT_INTSTAT, PORT_INT_MSI_BAD_DATA);
            if (spi)
                el2_vgic_spi_pulse_now(spi);
            /* the cause does not say which message: every message the guest enabled on the Wi-Fi function is raised */
            for (u32 m = 0, gc = __atomic_load_n(&g_msi_gc1, __ATOMIC_RELAXED); spi1 && m < gc; m++)
                el2_vgic_spi_pulse_now(spi1 + m);
            __atomic_fetch_add(&g_msi_fwd, 1, __ATOMIC_RELAXED);
            msi_trial(TRIAL_CAUSE);
        } else
            __atomic_fetch_add(&g_msi_spurious, 1, __ATOMIC_RELAXED);
        if (other) { /* a cause nobody here asked for holds the line: mask it, or the vector fires for ever */
            write32(g_port + PORT_INTMSK, read32(g_port + PORT_INTMSK) | other);
            __atomic_fetch_add(&g_msi_other, 1, __ATOMIC_RELAXED);
        }
        aic_unmask_irq(g_msi_pirq);
        msi_log();
        return true;
    }
    if (MSI_REAL) {
        int p = wlan_msi_event_pool(ev, g_msi_vec, MSI_POOL, aic->max_irq);

        if (p >= 0) {
            /* a function's own vector (the event read masked it): Wi-Fi's device message n is the guest's message n mod the count it enabled */
            bool wifi = (u32)p >= MSI_WIFI_POOL;
            u32 s = wifi ? wlan_msi_fn_spi(&g_frame, &(struct wlan_msi_fn){MSI_WIFI_POOL, MSI_WIFI_N, spi1, __atomic_load_n(&g_msi_gc1, __ATOMIC_RELAXED)},
                                           (u32)p - MSI_WIFI_POOL)
                         : (u32)p == MSI_BT_POOL ? spi : 0;

            msi_trial(TRIAL_VECTOR);
            if (s) {
                el2_vgic_spi_pulse_now(s);
                aic_unmask_irq(g_msi_vec + (u32)p);
                __atomic_fetch_add(&g_msi_fwd, 1, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_msi_vfwd[wifi], 1, __ATOMIC_RELAXED);
            } else /* its route is off, or no block has this index: it stays masked */
                __atomic_fetch_add(&g_msi_foreign, 1, __ATOMIC_RELAXED);
            msi_log();
            return true;
        }
    }
    if (!spi || !wlan_msi_event_is(ev, g_msi_vec, aic->max_irq))
        return false;
    el2_vgic_spi_pulse_now(spi);
    aic_unmask_irq(g_msi_vec); /* the event read masked it; the vGIC latch coalesces what comes before the guest takes it */
    __atomic_fetch_add(&g_msi_fwd, 1, __ATOMIC_RELAXED);
    msi_log();
    return true;
}

bool wlan_boot_irq_armed(void)
{
    return __atomic_load_n(&g_msi_spi, __ATOMIC_ACQUIRE) || __atomic_load_n(&g_msi_spi1, __ATOMIC_ACQUIRE);
}

bool wlan_boot_irq_take(void)
{
    u32 ev;

    if (!__atomic_load_n(&g_msi_spi, __ATOMIC_ACQUIRE) && !__atomic_load_n(&g_msi_spi1, __ATOMIC_ACQUIRE))
        return false;
    ev = aic_ack();
    if (!ev)
        return false;
    if (wlan_boot_irq_event(ev))
        return true;
    __atomic_fetch_add(&g_msi_foreign, 1, __ATOMIC_RELAXED);
    msi_log();
    return false;
}

void wlan_boot_launch(volatile struct dbg_mbox *mb)
{
    u64 t0 = get_ticks();
    bool ok;

    publish(mb);
    if (g_state != WLAN_BOOT_ST_RESERVED)
        return;
    g_guard = true;
    g_stop = false;
    ok = windows() && tables() && power_on() && port_up(false) && bus_and_bars();
    g_guard = false;
    g_state = ok && !g_stop ? WLAN_BOOT_ST_ROM : WLAN_BOOT_ST_FAILED;
    if (g_state == WLAN_BOOT_ST_ROM)
        msi_adt();
    if (g_state == WLAN_BOOT_ST_ROM)
        say("wlan-boot: module in its ROM stage, link up, waiting for the firmware (%lu ms)\n", ticks_to_msecs(get_ticks() - t0));
    else
        say("wlan-boot: launch bring-up FAILED (%lu ms); the guest gets an empty segment\n", ticks_to_msecs(get_ticks() - t0));
    printf("%s", g_log ? g_log->text : "wlan-boot: no log\n");
    dc_civac_range(g_log, sizeof(*g_log) + g_log->len + 1);
}

#ifndef WLAN_BAR_SEQ
#define WLAN_BAR_SEQ 0
#endif
#define BAR_SEQ_PAGES 0x2000u /* ipc_status .. exec_stage in the first 4 KiB page, the doorbells, sleep_control and ipc_control in the second */

bool wlan_boot_bar_ipa(u64 ipa)
{
    return WLAN_BAR_SEQ && g_held && ipa >= WLAN_BOOT_BAR_IPA && ipa < WLAN_BOOT_BAR_IPA + BAR_SEQ_PAGES;
}

bool wlan_boot_s2_unmap(struct el2_s2 *s)
{
    if (!g_held)
        return true;
    if (el2_s2_unmap(s, HP(0), g_held_size) &&
        (!WLAN_BAR_SEQ || (el2_s2_unmap_page(s, WLAN_BOOT_BAR_IPA) >= 0 && el2_s2_unmap_page(s, WLAN_BOOT_BAR_IPA + 0x1000) >= 0))) {
        g_unmapped = true;
        return true;
    }
    g_state = WLAN_BOOT_ST_FAILED;
    return false;
}

/* ---- the hypercall: the image sends ---- */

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

static bool dart_flush(u32 sid)
{
    wr(g_dart + 0x80, USBPT_DART_TLB_FLUSH_SID(sid));
    return poll("dart tlb flush", g_dart + 0x80, 0x80000000, 0, 100000);
}

static bool stream(u32 sid, u64 tbl)
{
    if (usbpt_dart_sid_ok(dart_rd, NULL, sid, tbl))
        return dart_flush(sid);
    if (usbpt_dart_sid_install(dart_rd, dart_wr, NULL, sid, tbl) || !dart_flush(sid) || !usbpt_dart_sid_ok(dart_rd, NULL, sid, tbl)) {
        say("wlan-boot: dart stream %u not installed (tcr 0x%08x ttbr 0x%08x)\n", sid, rd(g_dart + 0x1000 + 4 * sid), rd(g_dart + 0x1400 + 4 * sid));
        return false;
    }
    return true;
}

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

static void ptm_enable(void)
{
    static const u16 lat[5][2] = {{0x9c, 0x251}, {0x4d, 0x128}, {0x77, 0x112}, {0x3c, 0x8a}, {0x1e, 0x44}};
    u64 F = g_ecam + 0x100000;
    u32 r = ext_cap(g_ecam, 0x1f), e = ext_cap(F, 0x1f);

    if (r) {
        wr(g_port + 0x2b0, 1);
        for (u32 i = 0; i < 5 && !g_stop; i++) {
            wr(g_ecam + 0x328, (rd(g_ecam + 0x328) & ~0xfu) | i);
            wr(g_ecam + 0x318, (rd(g_ecam + 0x318) & ~0xfffu) | lat[i][0]);
            wr(g_ecam + 0x31c, (rd(g_ecam + 0x31c) & ~0xfffu) | lat[i][1]);
        }
        wr(g_ecam + r + 8, rd(g_ecam + r + 8) | 3);
    }
    if (e)
        wr(F + e + 8, rd(F + e + 8) | 1);
}

/* the control function's RID2SID slot, bus master, MSI into the held page (the ROM and every later stage announce themselves by MSI) */
static void ctl_endpoint(void)
{
    u64 F = g_ecam + 0x100000;

    wr(g_port + 0x3000 + 4 * SID_CTL, 0x80000000 | (SID_CTL << 16) | (1u << 8));
    wr(F + 0x04, (rd(F + 0x04) & 0xffff) | 0x6);
    wr(F + 0x54, (u32)IO_CTL_MSI);
    wr(F + 0x58, 0);
    wr(F + 0x5c, 0x4d51);
    wr(F + 0x50, rd(F + 0x50) | 0x00010000);
}

/* the image table behind nothing (its own page), address, size, doorbell; then image_response or the stage, bounded */
static u32 send_image(u64 plen, u32 db, u32 *stage_out)
{
    u64 *t = (u64 *)H(H_IMG_TBL);
    u32 v = 0, stage = 0, ms;

    t[0] = IO_BLOB;
    t[1] = plen;
    t[2] = 0;
    t[3] = 0;
    dc_civac_range(t, 0x20);
    sysop("dsb sy");
    wr(B_CTL + 0x8044, (u32)IO_IMG_TBL);
    wr(B_CTL + 0x8048, (u32)(IO_IMG_TBL >> 32));
    wr(B_CTL + 0x804c, 0x20);
    wr(B_CTL + db, 1);
    for (ms = 0; ms < 12000 && link_up(); ms += 10) {
        stage = rd(B_CTL + 0x8000);
        if (g_stop || (stage != 0 && stage != 1))
            break;
        v = rd(B_CTL + 0x8040);
        if (g_stop || v)
            break;
        mdelay(10);
    }
    say("wlan-boot: image (doorbell 0x%x): response %u after %u ms, exec_stage %u\n", db, v, ms, stage);
    *stage_out = stage;
    return v;
}

/* the os stage's memswap hand-over to the Bluetooth function: its `mswb` region of the secondary memory copied into the working copy,
 * whose device address (stream 3) and length go into the function's config 0xf88/0xf8c/0xf90 (CentauriSubsystem::SetupMemSwapRegion) */
static bool memswap_bt(u64 F2)
{
    const u32 *sh = (const u32 *)H(H_SEC);
    u32 off = 0, len = 0;

    dc_civac_range(H(H_SEC), 0x4000);
    for (u32 i = 0; i < sh[10] && i < 64; i++)
        if (sh[12 + 4 * i] == 0x6277736du) { /* 'mswb' */
            off = sh[13 + 4 * i];
            len = sh[14 + 4 * i];
        }
    if (!len || len > H_WC_MAX || (u64)off + len > H_SEC_MAX) {
        say("wlan-boot: no mswb region (off 0x%x len 0x%x)\n", off, len);
        return false;
    }
    dc_civac_range(H(H_SEC + off), len);
    memcpy(H(H_WC), H(H_SEC + off), len);
    dc_civac_range(H(H_WC), len);
    sysop("dsb sy");
    wr(F2 + 0xf88, (u32)IO_WC);
    wr(F2 + 0xf8c, 0);
    wr(F2 + 0xf90, len);
    say("wlan-boot: bt memswap: mswb +0x%x len 0x%x -> iova 0x%lx; cfg 0xf88=0x%08x 0xf90=0x%08x\n", off, len, (u64)IO_WC, rd(F2 + 0xf88),
        rd(F2 + 0xf90));
    return true;
}

/* The MSI doorbell is a device address inside the guest's window (0xfffff000 = guest RAM at PA 2^40 + 0xfffff000): when the port's capture does not take the
 * function's MSI, the write would land in the guest's memory. The doorbell's 16 KiB page has no leaf in stream 3, so such a write is a DART fault (stage_watch logs
 * the DART error) and never a changed word of Windows' RAM. obbt keeps its buffer off that page. Before stream 3 is installed, as s3_super. */
static void msi_hole(void)
{
    u64 iova = g_msi_db & ~(u64)(USBPT_DART_PAGE - 1);
    void *l2;
    int n;

    if (!g_msi_ok)
        return;
    n = wlan_dart_leaves(H(H_BT_TBL), g_bt_tbl_bytes, HP(H_BT_TBL), iova, ~0ULL, USBPT_DART_PAGE);
    l2 = wlan_dart_page(H(H_BT_TBL), g_bt_tbl_bytes, HP(H_BT_TBL), iova, 2);
    if (l2) {
        dc_civac_range(l2, USBPT_DART_PAGE);
        sysop("dsb sy");
    }
    say("wlan-boot: msi: stream 3 has no leaf at the doorbell page 0x%lx (%d leaf cleared)\n", iova, n);
}

/* WLAN_S3_SUPER=1: stream 3 maps the blob as stream 1 does (the secondary memory, the image table and the MSI page are in its table from the build, wlan_plan_bt).
 * Called before stream 3 is installed, so no table the DART walks is edited, and the page is cleaned for the walker. */
static bool s3_super(u64 pa, u64 plen)
{
    int n = wlan_dart_leaves(H(H_BT_TBL), g_bt_tbl_bytes, HP(H_BT_TBL), IO_BLOB, pa, plen);
    void *l2 = wlan_dart_page(H(H_BT_TBL), g_bt_tbl_bytes, HP(H_BT_TBL), IO_BLOB, 2);

    if (n <= 0 || !l2) {
        say("wlan-boot: stream 3 superset: blob leaves %d: refused\n", n);
        return false;
    }
    dc_civac_range(l2, USBPT_DART_PAGE);
    sysop("dsb sy");
    say("wlan-boot: stream 3 superset: sec %u img+msi %u blob %d leaves; the blob stays mapped after the hand-over\n", H_SEC_MAX / (u32)USBPT_DART_PAGE,
        IO_IMG_SIZE / (u32)USBPT_DART_PAGE, n);
    return true;
}

#ifdef WLAN_FN1_RESET
static u32 g_ww_off, g_ww_len; /* the memswap region of the Wi-Fi function in the secondary memory (msww) */
static u32 g_fn1_exp;          /* offset of its PCI Express capability, 0: none */
static u32 g_fn1_id[3];        /* its words 0x00, 0x08 and 0x2c, for the guest while it is being reset */
#endif

/* WLAN_FN1, after the Bluetooth function is up (a failure here leaves the Wi-Fi function EL2's and hidden; Bluetooth goes on): BAR0, stream 2 on the Bluetooth
 * stream's table, its RID2SID slot, memory and bus master, the memswap hand-over of `msww` (CentauriAlpha's CentauriSubsystem::SetupMemSwapRegion, the same three
 * configuration words), then exec_stage (BAR0 + 0x08) and ipc_status (+ 0x0c): the two registers of the function's plist that may be read here. Its main stage
 * is not started. */
static void fn1_up(void)
{
    u64 F1 = g_ecam + 0x101000;
    const u32 *sh = (const u32 *)H(H_SEC);
    u32 sz[6], off = 0, len = 0, st, ipc = 0xff, p;

    wr(F1 + 0x04, rd(F1 + 0x04) & 0xfff8);
    for (u32 i = 0; i < 6; i++) {
        u32 was = rd(F1 + 0x10 + 4 * i);

        wr(F1 + 0x10 + 4 * i, ~0u);
        sz[i] = rd(F1 + 0x10 + 4 * i);
        wr(F1 + 0x10 + 4 * i, was);
    }
    say("wlan-boot: wifi 01:00.1 id 0x%08x class 0x%08x bars size as %08x %08x %08x %08x %08x %08x, cap ptr 0x%02x\n", rd(F1), rd(F1 + 0x08), sz[0], sz[1], sz[2],
        sz[3], sz[4], sz[5], rd(F1 + 0x34) & 0xff);
    if (g_stop || (sz[0] & ~0xfu) != 0xffff0000u || sz[1] != 0xffffffffu) {
        say("wlan-boot: wifi: BAR0 is not 64 KiB of 64-bit memory: the function stays hidden\n");
        return;
    }
    wr(F1 + 0x10, BAR0_WIFI);
    wr(F1 + 0x14, 0);
    if (!stream(SID_WIFI, HP(H_BT_TBL)))
        return;
    wr(g_port + 0x3000 + 4 * SID_WIFI, 0x80000000 | (SID_WIFI << 16) | (1u << 8) | 1);
    wr(F1 + 0x04, (rd(F1 + 0x04) & 0xffff) | 0x6);
    for (u32 i = 0; i < sh[10] && i < 64; i++)
        if (sh[12 + 4 * i] == 0x7777736du) { /* 'msww' */
            off = sh[13 + 4 * i];
            len = sh[14 + 4 * i];
        }
    if (!len || len > H_WWC_MAX || (u64)off + len > H_SEC_MAX) {
        say("wlan-boot: wifi: no msww region (off 0x%x len 0x%x): the function stays hidden\n", off, len);
        return;
    }
#ifdef WLAN_FN1_RESET
    g_ww_off = off;
    g_ww_len = len;
#endif
    dc_civac_range(H(H_SEC + off), len);
    memcpy(H(g_wwc_off), H(H_SEC + off), len);
    dc_civac_range(H(g_wwc_off), len);
    sysop("dsb sy");
    wr(F1 + 0xf88, (u32)IO_WWC);
    wr(F1 + 0xf8c, 0);
    wr(F1 + 0xf90, len);
    for (p = rd(F1 + 0x34) & 0xfc, st = 0; p >= 0x40 && st < 16 && !g_stop; st++) {
        u32 w = rd(F1 + p);

        say("wlan-boot: wifi cap 0x%02x: 0x%08x\n", p, w);
        if ((w & 0xff) == 0x05 && !g_fn1_msi)
            g_fn1_msi = p;
#ifdef WLAN_FN1_RESET
        if ((w & 0xff) == 0x10 && !g_fn1_exp)
            g_fn1_exp = p;
#endif
        p = (w >> 8) & 0xfc;
    }
    /* The Wi-Fi firmware latches its MSI enable bit when it posts exec_stage 2 and asserts at ipc_control = 1 if it was off (aciw 0x147d78; runs wifi1-a1, b1, b3
     * against c1). So the real capability is enabled here, before the function starts its os stage, pointed at the port's doorbell with the port's capture on and
     * its cause still masked, and it stays enabled: the guest's capability only decides whether the port's interrupt is forwarded (msi_program1). */
    if (g_msi_ok && g_fn1_msi) {
        u32 c = g_fn1_msi, ctl = rd(F1 + c), mmc = (ctl >> 17) & 7;

        wr(g_port + 0x16c, (u32)g_msi_db & 0xfffffff0u);
        wr(g_port + 0x170, (u32)(g_msi_db >> 32) & 0x3ffu);
        msi_dart_bypass();
        msi_map();
        wr(g_port + 0x124, 1);
        wr(F1 + c + 4, (u32)g_msi_db);
        /* the function's data base is its block's first pool index (the firmware keeps what it sees at this first enable) */
        wr(F1 + c + 8, ctl & 0x00800000u ? (u32)(g_msi_db >> 32) : (MSI_REAL ? MSI_WIFI_POOL : 0));
        if (ctl & 0x00800000u)
            wr(F1 + c + 12, MSI_REAL ? MSI_WIFI_POOL : 0);
        wr(F1 + c, (ctl & ~0x00700000u) | (mmc > 4 ? 4 : mmc) << 20 | 0x00010000u);
        say("wlan-boot: wifi device msi 0x%08x addr 0x%08x enabled early, port 0x124 0x%x mask 0x%08x\n", rd(F1 + c), rd(F1 + c + 4), rd(g_port + 0x124),
            rd(g_port + PORT_INTMSK));
    }
    /* run wifi1-fn1a: the function still reads exec_stage 0 right after the hand-over words and 2 later: it starts once it has its working copy */
    {
        u32 ms;

        for (ms = 0, st = rd(B_WIFI + 0x08); st != 2 && st != 3 && ms < 3000 && link_up() && !g_stop; ms += 10) {
            mdelay(10);
            st = rd(B_WIFI + 0x08);
        }
        say("wlan-boot: wifi exec_stage %u after %u ms\n", st, ms);
    }
    if (st == 2)
        ipc = rd(B_WIFI + 0x0c);
    say("wlan-boot: wifi memswap: msww +0x%x len 0x%x -> iova 0x%lx; bar0 0x%08x cmd 0x%08x rid2sid[2] 0x%08x msi cap 0x%x exec_stage %u ipc_status %u, cfg 0xf80 0x%x\n",
        off, len, (u64)IO_WWC, rd(F1 + 0x10), rd(F1 + 0x04), rd(g_port + 0x3000 + 4 * SID_WIFI), g_fn1_msi, st, ipc, rd(F1 + 0xf80));
    for (u32 i = 0; i < 16; i += 4)
        say("wlan-boot: port msi map %u..%u: 0x%08x 0x%08x 0x%08x 0x%08x\n", i, i + 3, rd(g_port + 0x3800 + 4 * i), rd(g_port + 0x3804 + 4 * i),
            rd(g_port + 0x3808 + 4 * i), rd(g_port + 0x380c + 4 * i));
    g_fn1_up = !g_stop && st == 2 && ipc == 0;
    say("wlan-boot: wifi: %s\n", g_fn1_up ? "the function is the guest's, device 00:01.0" : "not in its os stage with ipc_status 0: hidden");
}

#ifdef WLAN_REENUM_RETRY
/* step 2 of boot() as it is there, except that the ids are waited for: the reset of the link that lets the module go on from its ROM stage, then its three functions
 * and its next stage */
static bool reenumerate(u64 F)
{
    u32 stage, ms;

    if (!port_up(true) || !bus_and_bars())
        return false;
    for (u32 i = 0; i < 3; i++)
        if (fn_id(F + 0x1000 * i, 0x1901106b + 0x10000 * i) != 0x1901106b + 0x10000 * i)
            return false;
    ctl_endpoint();
    ptm_enable();
    mdelay(15);
    for (ms = 0, stage = rd(B_CTL + 0x8000); stage == 4 && ms < 3000 && link_up(); ms += 20) {
        mdelay(20);
        stage = rd(B_CTL + 0x8000);
    }
    say("wlan-boot: 1901/1902/1903 on the bus, exec_stage %u\n", stage);
    return !g_stop && stage == 1;
}
static bool reenumerate_bounded(u64 F)
{
    u64 t0 = get_ticks();
    u32 tries = 0, ms;

    g_reenum_ran = true;
    g_id_wait = 0; /* the launch has waited for its own */
    while (!reenumerate(F)) {
        bool up = link_up(); /* without a link nobody is asked for an id */

        ms = (u32)ticks_to_msecs(get_ticks() - t0);
        tries++;
        say("wlan-boot: re-enumeration %u failed after %u ms: link %u, port 0x208 0x%08x 0x804 0x%08x, ids 0x%08x 0x%08x 0x%08x\n", tries, ms, up, rd(g_port + 0x208),
            rd(g_port + 0x804), up ? id_rd(F) : 0, up ? id_rd(F + 0x1000) : 0, up ? id_rd(F + 0x2000) : 0);
        g_reenum_bad = tries;
        g_reenum_ms = ms;
        if (g_stop || !wlan_reenum_again(tries, ms))
            return false;
    }
    g_reenum_ms = (u32)ticks_to_msecs(get_ticks() - t0);
    if (tries)
        say("wlan-boot: re-enumeration good at try %u\n", tries + 1);
    return true;
}
/* The console hears what only `wlan log` knows, which the next boot overwrites. A boot in which nothing had to be waited for or done again prints nothing. Otherwise one line with
 * a fixed beginning, "wlan-boot: retry: found" or "wlan-boot: retry: still missing"; before it, when the hand-over failed, the end of the log with the reason. Line by line: a
 * printf ends after 511 characters, and each gets one time stamp. */
static void reenum_report(s64 rc)
{
    const char *p, *e;

    if (rc != WLAN_BOOT_OK && g_log) {
        p = g_log->text + (g_log->len > 1800 ? g_log->len - 1800 : 0);
        if (p != g_log->text && strchr(p, '\n')) /* a line that begins before the window */
            p = strchr(p, '\n') + 1;
        for (; *p; p = e) {
            e = strchr(p, '\n') ? strchr(p, '\n') + 1 : p + strlen(p);
            printf("%.*s", (int)(e - p), p);
        }
    }
    if (g_reenum_ran && (g_reenum_bad || g_id_wait))
        printf("wlan-boot: retry: %s, %u of %u tries failed, %u ms in all, longest wait for an id %u ms\n", rc == WLAN_BOOT_E_REENUM ? "still missing" : "found", g_reenum_bad,
               WLAN_REENUM_MAX, g_reenum_ms, g_id_wait);
}
#endif

static s64 boot(u64 pa, u64 len)
{
    u64 F = g_ecam + 0x100000, F2 = F + 0x2000, plen = (len + 0x3fff) & ~0x3fffull;
    const u32 *h = (const u32 *)(uintptr_t)pa;
    u32 stage = 0, v, ms;
    int n;

    /* 0. the blob: an ftab ('rkosftab') with the manifest at header words 4/5 (ACFUFTABFile::setManifestOnData), zero-padded */
    dc_civac_range((void *)(uintptr_t)pa, 0x4000);
    if (h[8] != 0x736f6b72 || h[9] != 0x62617466 || !h[4] || !h[5] || (u64)h[4] + h[5] > len) {
        say("wlan-boot: the blob is not an ftab with a manifest (0x%08x 0x%08x)\n", h[8], h[9]);
        return WLAN_BOOT_E_ARGS;
    }
    memset((void *)(uintptr_t)(pa + len), 0, plen - len);
    dc_civac_range((void *)(uintptr_t)pa, plen);
    n = wlan_dart_leaves(H(H_CTL_TBL), H_IMG_TBL, HP(H_CTL_TBL), IO_BLOB, pa, plen);
    dc_civac_range(H(H_CTL_TBL), H_IMG_TBL);
    sysop("dsb sy");
    if (n <= 0 || !link_up() || rd(B_CTL + 0x8000) != 0 || !stream(SID_CTL, HP(H_CTL_TBL))) {
        say("wlan-boot: not in ROM stage or no stream (leaves %d)\n", n);
        return WLAN_BOOT_E_ROM;
    }
    say("wlan-boot: blob %lx+%lx, %u entries, manifest +0x%x; stream 1 maps it at iova 0x%lx\n", pa, len, h[10], h[4], (u64)IO_BLOB);

    /* 1. ROM stage: RID2SID, bus master, retrain, PTM, boot flags 0, host platform id, MSI, the image */
    ctl_endpoint();
    {
        u32 lc = rd(g_ecam + 0x80);

        wr(g_ecam + 0x80, (lc & 0xffff) | 0x20);
        mdelay(2);
        (void)poll("retrain", g_ecam + 0x80, 0x08000000, 0, 200000);
        mdelay(20);
        if (!link_up())
            return WLAN_BOOT_E_ROM;
    }
    ptm_enable();
    wr(B_CTL + 0x803c, 0);
    {
        int ch = adt_path_offset(adt, "/chosen");
        u32 chip = 0, board = 0, l = 0;
        const void *p;

        if (ch >= 0 && (p = adt_getprop(adt, ch, "chip-id", &l)) && l >= 4)
            memcpy(&chip, p, 4);
        if (ch >= 0 && (p = adt_getprop(adt, ch, "board-id", &l)) && l >= 4)
            memcpy(&board, p, 4);
        wr(B_CTL + 0x807c, (chip & 0xffff) | ((board & 0x7fff) << 16));
    }
    v = send_image(plen, 0x9000, &stage);
    if (g_stop || v != 1)
        return WLAN_BOOT_E_ROM;
    for (ms = 0; ms < 3000 && link_up() && (stage = rd(B_CTL + 0x8000)) != 4; ms += 20)
        mdelay(20);
    say("wlan-boot: exec_stage %u %u ms after the ROM image (4 = preboot)\n", stage, ms);
    if (stage != 4)
        return WLAN_BOOT_E_ROM;

    /* 2. re-enumeration (CentauriControl::ExecStageChanged(4) -> TriggerReenumeration), the bus, the window and BARs again */
#ifdef WLAN_REENUM_RETRY
    if (!reenumerate_bounded(F))
        return WLAN_BOOT_E_REENUM;
#else
    if (!port_up(true) || !bus_and_bars())
        return WLAN_BOOT_E_REENUM;
    if (rd(F) != 0x1901106b || rd(F + 0x1000) != 0x1902106b || rd(F2) != 0x1903106b) {
        say("wlan-boot: functions after the re-enumeration: 0x%08x 0x%08x 0x%08x\n", rd(F), rd(F + 0x1000), rd(F2));
        return WLAN_BOOT_E_REENUM;
    }
    ctl_endpoint();
    ptm_enable();
    mdelay(15);
    for (ms = 0, stage = rd(B_CTL + 0x8000); stage == 4 && ms < 3000 && link_up(); ms += 20) {
        mdelay(20);
        stage = rd(B_CTL + 0x8000);
    }
    say("wlan-boot: 1901/1902/1903 on the bus, exec_stage %u\n", stage);
    if (g_stop || stage != 1)
        return WLAN_BOOT_E_REENUM;
#endif

    /* 3. the secondary memory (createSecondaryFtab): the `2ftb` header at its start, the rest zero, its address and length in 0xf88..0xf90 */
    {
        const u8 *sec = NULL;
        u32 seclen = 0, ext = 0;

        for (u32 i = 0; i < h[10] && i < 256; i++)
            if (h[12 + 4 * i] == 0x62746632) { /* '2ftb' */
                sec = (const u8 *)(uintptr_t)pa + h[13 + 4 * i];
                seclen = h[14 + 4 * i];
            }
        if (sec && seclen >= 0x40 && seclen <= 0x4000) {
            const u32 *sh = (const u32 *)sec;

            for (u32 i = 0; i < sh[10] && 0x30 + 16 * (i + 1) <= seclen; i++)
                if (sh[13 + 4 * i] + sh[14 + 4 * i] > ext)
                    ext = sh[13 + 4 * i] + sh[14 + 4 * i];
        }
        if (!ext || ext > H_SEC_MAX) {
            say("wlan-boot: no usable 2ftb entry (header %u bytes, extent 0x%x)\n", seclen, ext);
            return WLAN_BOOT_E_OS;
        }
        memset(H(H_SEC), 0, H_SEC_MAX);
        memcpy(H(H_SEC), sec, seclen);
        dc_civac_range(H(H_SEC), H_SEC_MAX);
        sysop("dsb sy");
        wr(F + 0xf88, (u32)IO_SEC);
        wr(F + 0xf8c, 0);
        wr(F + 0xf90, ext);
        say("wlan-boot: secondary memory: %u-byte header, extent 0x%x at iova 0x%lx\n", seclen, ext, (u64)IO_SEC);
    }

    /* 4. the second image, boot-stage doorbell; the stage is the answer */
    (void)send_image(plen, 0x9070, &stage);
    for (ms = 0; stage != 2 && stage != 3 && ms < 3000 && link_up(); ms += 20) {
        mdelay(20);
        stage = rd(B_CTL + 0x8000);
    }
    say("wlan-boot: exec_stage %u after the second image (2 = os)\n", stage);
    if (g_stop || stage != 2)
        return WLAN_BOOT_E_OS;

    /* 5. the Bluetooth function: BAR0, stream 3 and its RID2SID slot before the memswap hand-over, memory and bus master on (the module may
     *    page from the working copy from now on), then its own exec_stage and ipc_status; MSI stays off for the guest's driver */
    wr(F2 + 0x04, rd(F2 + 0x04) & 0xfff8);
    wr(F2 + 0x10, BAR0_BT);
    wr(F2 + 0x14, 0);
    if (S3_SUPER && !s3_super(pa, plen))
        return WLAN_BOOT_E_BT;
    msi_hole();
    if (!stream(SID_BT, HP(H_BT_TBL)))
        return WLAN_BOOT_E_BT;
    wr(g_port + 0x3000 + 4 * SID_BT, 0x80000000 | (SID_BT << 16) | (1u << 8) | 2);
    wr(F2 + 0x04, (rd(F2 + 0x04) & 0xffff) | 0x6);
    if (!memswap_bt(F2))
        return WLAN_BOOT_E_BT;
    v = rd(B_BT + 0x18);
    if (v == 2)
        v |= rd(B_BT + 0x00) << 8;
    say("wlan-boot: bt 01:00.2 bar0 0x%08x cmd 0x%08x rid2sid[3] 0x%08x exec_stage %u ipc_status %u\n", rd(F2 + 0x10), rd(F2 + 0x04),
        rd(g_port + 0x3000 + 4 * SID_BT), v & 0xff, v >> 8);
    if (g_stop || v != 2)
        return WLAN_BOOT_E_BT;

    if (FN1)
        fn1_up();

    /* 6. the blob leaves stream 1: the guest gets its buffer back, and a late read by the module faults instead of reading guest memory (WLAN_S3_SUPER:
     *    it stays, in both streams: a diagnostic build, where a late read of the blob must not be the fault) */
    if (!S3_SUPER) {
        (void)wlan_dart_leaves(H(H_CTL_TBL), H_IMG_TBL, HP(H_CTL_TBL), IO_BLOB, ~0ULL, plen);
        dc_civac_range(H(H_CTL_TBL), H_IMG_TBL);
        sysop("dsb sy");
        (void)dart_flush(SID_CTL);
    } else
        say("wlan-boot: WLAN_S3_SUPER: the blob stays mapped in streams 1 and 3\n");
    say("wlan-boot: dart err 0x%08x 0x%08x 0x%08x, exec_stage %u: the Bluetooth function is the guest's\n", rd(g_dart + 0x100),
        rd(g_dart + 0x170), rd(g_dart + 0x174), rd(B_CTL + 0x8000));
    return WLAN_BOOT_OK;
}

static DECLARE_SPINLOCK(g_lock);
static u64 g_t_up;          /* the hand-over's end */
static u32 g_stage_seen;    /* the Bluetooth function's exec_stage at the latest guest ECAM access */

/* ---- the diagnostics poll (wlan_boot_poll): what the module and the DART tables do after the hand-over ----
 * The bt4 run: the Bluetooth function aborts (exec_stage 3) 2 s after the guest's driver starts the ACIPC main stage, the control processor
 * with it, and the stream-3 L0 page read as zeros afterwards. Two causes are open: the table is overwritten before the chip's first DMA (the context
 * info fetch), or the table is intact and the context info is what the firmware refuses. This log orders the events: every value that changes,
 * with the time since the hand-over, and the first table page that differs from its snapshot. Read-only; the guarded reads are the registers the
 * run's reads already used (a fault marks the register dead and stops reading it). */

#define PAGE USBPT_DART_PAGE
#define POLL_FAST_US 10000u        /* the first minute after the hand-over */
#define POLL_FAST_FOR_US 60000000u
#define POLL_SLOW_US 100000u
#define POLL_NOISY_KEEP 2048u      /* port and DART error words may flip often: they stop 2 KiB before the end, the stage and table lines go on */
#define POLL_KEEP 1024u

static bool g_poll_on;
static u64 g_t_up_us, g_poll_due_us;
static u32 g_poll_skips;
static bool g_pv_valid, g_pv_link = true;
static u32 g_pv[WLAN_BOOT_PV_N], g_pv_dead;

static __attribute__((format(printf, 2, 3))) void pol(u32 keep, const char *fmt, ...)
{
    char *t = g_log->text + g_log->cap;
    va_list ap;
    u32 old = g_log->poll_len, left = g_log->poll_cap - old;
    int n;

    if (left < 2 + keep) {
        g_log->poll_drops++;
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(t + old, left, fmt, ap);
    va_end(ap);
    if (n > 0)
        g_log->poll_len += (u32)n < left ? (u32)n : left - 1;
    dc_civac_range(t + old, g_log->poll_len - old + 1);
}

/* a page of a built table (level 0 = L0, 1 = L1, 2 = the L2 page of iova) into the list: its copy and CRC */
static void tbl_add(const char *name, u8 *buf, u64 size, u64 iova, int level)
{
    u8 *p;
    struct tbl_pg *t;

    if (!g_snap || g_tbl_n >= TBL_MAX)
        return;
    p = wlan_dart_page(buf, size, (u64)(uintptr_t)buf, iova, level);
    if (!p)
        return;
    for (u32 i = 0; i < g_tbl_n; i++)
        if (g_tbl[i].p == p)
            return;
    t = &g_tbl[g_tbl_n];
    dc_civac_range(p, PAGE);
    *t = (struct tbl_pg){.name = name, .p = p, .snap = g_snap + (u64)g_tbl_n * PAGE};
    memcpy(t->snap, p, PAGE);
    t->crc = dbg_crc32(0, p, PAGE);
    g_tbl_n++;
}

/* the hand-over succeeded: the pages every DMA of the two streams goes through, their CRC32 (the monitor's `crc32 <addr> 0x4000` gives the same) and a
 * copy. Stream 1 (control): L0, L1, the L2 pages of the blob (cleared at the end of boot()) and of the secondary memory and image table. Stream 3
 * (Bluetooth): L0, L1, the L2 pages of the working copy and of the first and the last 32 MiB of the guest window. */
static void tbl_snapshot(void)
{
    u64 first = g_win_base - WLAN_BOOT_DMA_OFFSET, last = g_win_base + g_win_size - 1 - WLAN_BOOT_DMA_OFFSET;

    g_tbl_n = 0;
    tbl_add("s1 L0", H(H_CTL_TBL), H_IMG_TBL, IO_BLOB, 0);
    tbl_add("s1 L1", H(H_CTL_TBL), H_IMG_TBL, IO_BLOB, 1);
    tbl_add("s1 L2 blob", H(H_CTL_TBL), H_IMG_TBL, IO_BLOB, 2);
    tbl_add("s1 L2 sec+img", H(H_CTL_TBL), H_IMG_TBL, IO_SEC, 2);
    tbl_add("s3 L0", H(H_BT_TBL), g_bt_tbl_bytes, IO_WC, 0);
    tbl_add("s3 L1 wc", H(H_BT_TBL), g_bt_tbl_bytes, IO_WC, 1);
    tbl_add("s3 L2 wc", H(H_BT_TBL), g_bt_tbl_bytes, IO_WC, 2);
    if (S3_SUPER) {
        tbl_add("s3 L2 blob", H(H_BT_TBL), g_bt_tbl_bytes, IO_BLOB, 2);
        tbl_add("s3 L2 sec+img", H(H_BT_TBL), g_bt_tbl_bytes, IO_SEC, 2);
    }
    tbl_add("s3 L1 win-first", H(H_BT_TBL), g_bt_tbl_bytes, first, 1);
    tbl_add("s3 L2 win-first", H(H_BT_TBL), g_bt_tbl_bytes, first, 2);
    tbl_add("s3 L1 win-last", H(H_BT_TBL), g_bt_tbl_bytes, last, 1);
    tbl_add("s3 L2 win-last", H(H_BT_TBL), g_bt_tbl_bytes, last, 2);
    g_log->tbl_n = g_tbl_n;
    pol(0, "tables at the hand-over: %u pages of %lu bytes (crc32 as `crc32 <addr> 0x4000`)\n", g_tbl_n, (u64)PAGE);
    for (u32 i = 0; i < g_tbl_n; i++)
        pol(0, "  tbl[%u] %s @0x%lx crc 0x%08x\n", i, g_tbl[i].name, (u64)(uintptr_t)g_tbl[i].p, g_tbl[i].crc);
    if (S3_ZALIAS) {
        g_log->trap_on = 2;
        pol(0, "stream 3 zero alias on: zero page @0x%lx behind every unmapped page of IOVA [0x%lx, +0x%lx)\n", (u64)(uintptr_t)g_scratch[0], (u64)WLAN_BOOT_IOVA_RSVD,
            (u64)WLAN_BOOT_IOVA_RSVD_SIZE);
    }
    if (S3_TRAP) {
        g_log->trap_on = 1;
        pol(0, "stream 3 catch-all on: scratch 0 @0x%lx (IOVA below 1 GiB), scratch 1 @0x%lx (the rest of the 40-bit space), marker 0x%08x + class << 12 + word\n",
            (u64)(uintptr_t)g_scratch[0], (u64)(uintptr_t)g_scratch[1], wlan_trap_word(0, 0));
    }
}

/* true while every page equals its snapshot. Each page is cleaned and invalidated first, so the compare reads the DRAM the DART walker reads. The
 * first difference of a page is logged with the page, both CRCs, the first differing word and how much of the page is non-zero. */
static bool tbl_check(u64 ms)
{
    u32 bad = 0;

    for (u32 i = 0; i < g_tbl_n; i++) {
        struct tbl_pg *t = &g_tbl[i];
        const u64 *a = (const u64 *)t->p, *b = (const u64 *)t->snap;
        u32 diff = 0, nz = 0, k0 = 0;

        dc_civac_range(t->p, PAGE);
        for (u32 k = 0; k < PAGE / 8; k++) {
            if (a[k] != b[k] && !diff++)
                k0 = k;
            nz += a[k] != 0;
        }
        if (!diff) {
            if (t->bad) {
                t->bad = false;
                pol(0, "+%lu ms: TABLE %s is back to its snapshot\n", ms, t->name);
            }
            continue;
        }
        bad++;
        if (!t->bad) {
            t->bad = true;
            if (!g_log->tbl_first_ms)
                g_log->tbl_first_ms = (u32)ms + 1;
            pol(0, "+%lu ms: TABLE %s @0x%lx CHANGED: crc 0x%08x -> 0x%08x, %u of %u words differ, first +0x%x 0x%lx -> 0x%lx, %u words non-zero\n", ms,
                t->name, (u64)(uintptr_t)t->p, t->crc, dbg_crc32(0, t->p, PAGE), diff, (u32)(PAGE / 8), k0 * 8, b[k0], a[k0], nz);
        }
    }
    g_log->tbl_bad = bad;
    return !bad;
}

static bool prd(u64 pa, u32 *v)
{
    u64 x = 0, esr = 0;

    for (int k = 0; k < 2; k++) /* once more: the guard is global, a fault of another core inside the window counts here too */
        if (!io_rd(NULL, pa, 4, &x, &esr)) {
            *v = (u32)x;
            return true;
        }
    return false;
}

static u64 pv_pa(u32 i)
{
    switch (i) {
    case WLAN_BOOT_PV_BT_STAGE:
        return B_BT + 0x18;
    case WLAN_BOOT_PV_BT_IPC:
        return B_BT + 0x00;
    case WLAN_BOOT_PV_CTL_STAGE:
        return B_CTL + 0x8000;
    case WLAN_BOOT_PV_F80_0:
    case WLAN_BOOT_PV_F80_1:
    case WLAN_BOOT_PV_F80_2:
        return g_ecam + 0x100000 + 0x1000ull * (i - WLAN_BOOT_PV_F80_0) + 0xf80;
    case WLAN_BOOT_PV_PORT100:
        return g_port + 0x100;
    case WLAN_BOOT_PV_DART100:
        return g_dart + 0x100;
    case WLAN_BOOT_PV_DART170:
        return g_dart + 0x170;
    case WLAN_BOOT_PV_BT_STS:
        return g_ecam + 0x102000 + 0x04;
    default:
        return g_dart + 0x174;
    }
}

static bool pv_device_side(u32 i)
{
    return i <= WLAN_BOOT_PV_F80_2 || i == WLAN_BOOT_PV_BT_STS; /* behind the link: not read while it is down */
}

static void pv_change(u32 i, u64 ms, u32 was, u32 now, bool tables_ok)
{
    const char *tbl = tables_ok ? "tables intact" : "TABLES CHANGED";

    switch (i) {
    case WLAN_BOOT_PV_BT_STAGE:
        pol(POLL_KEEP, "+%lu ms: bt exec_stage %u -> %u (ctl %u, %s)\n", ms, was, now, g_pv[WLAN_BOOT_PV_CTL_STAGE], tbl);
        break;
    case WLAN_BOOT_PV_BT_IPC:
        pol(POLL_KEEP, "+%lu ms: bt ipc_status %u -> %u (exec_stage %u, %s)\n", ms, was, now, g_pv[WLAN_BOOT_PV_BT_STAGE], tbl);
        break;
    case WLAN_BOOT_PV_CTL_STAGE:
        pol(POLL_KEEP, "+%lu ms: ctl exec_stage %u -> %u (bt %u, %s)\n", ms, was, now, g_pv[WLAN_BOOT_PV_BT_STAGE], tbl);
        break;
    case WLAN_BOOT_PV_F80_0:
    case WLAN_BOOT_PV_F80_1:
    case WLAN_BOOT_PV_F80_2:
        pol(POLL_KEEP, "+%lu ms: cfg 0xf80 of 01:00.%u 0x%x -> 0x%x (bt %u, ctl %u, %s)\n", ms, i - WLAN_BOOT_PV_F80_0, was, now, g_pv[WLAN_BOOT_PV_BT_STAGE],
            g_pv[WLAN_BOOT_PV_CTL_STAGE], tbl);
        break;
    case WLAN_BOOT_PV_PORT100:
        pol(POLL_NOISY_KEEP, "+%lu ms: port+0x100 0x%08x -> 0x%08x\n", ms, was, now);
        break;
    case WLAN_BOOT_PV_BT_STS:
        pol(POLL_KEEP, "+%lu ms: bt cmd/sts 0x%08x -> 0x%08x%s%s%s (exec_stage %u, ipc_status %u, port+0x100 0x%08x)\n", ms, was, now,
            now >> 28 & 1 ? " COMPLETER ABORT RECEIVED (status bit 12)" : "", now >> 27 & 1 ? " signaled target abort (bit 11)" : "",
            now >> 29 & 1 ? " received master abort (bit 13)" : "", g_pv[WLAN_BOOT_PV_BT_STAGE], g_pv[WLAN_BOOT_PV_BT_IPC], g_pv[WLAN_BOOT_PV_PORT100]);
        break;
    default:
        pol(POLL_NOISY_KEEP, "+%lu ms: dart err 0x%x 0x%08x -> 0x%08x\n", ms, i == WLAN_BOOT_PV_DART100 ? 0x100u : i == WLAN_BOOT_PV_DART170 ? 0x170u : 0x174u,
            was, now);
        break;
    }
}

static __attribute__((format(printf, 3, 4))) int cat(char *buf, u32 cap, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return n > 0 && (u32)n < cap ? n : 0;
}

/* WLAN_S3_TRAP=1: each scratch page against its marker, cleaned and invalidated first so the compare reads the DRAM the module wrote. The first change of a page is
 * logged with the page, the in-page offset, the words that differ, and the Bluetooth function's state at that poll; a later change of the count is logged shortly. */
static void trap_check(u64 ms)
{
    static const char *const where[WLAN_TRAP_CLASSES] = {"IOVA below 1 GiB", "IOVA 1 GiB and above"};

    for (u32 k = 0; k < WLAN_TRAP_CLASSES; k++) {
        u32 first, n, shown = 0, w;
        char words[200] = "";
        int len = 0;

        dc_civac_range(g_scratch[k], PAGE);
        n = wlan_trap_diff(g_scratch[k], k, &first);
        g_log->trap_n[k] = n;
        g_log->trap_off[k] = first * 4;
        g_log->trap_val[k] = g_scratch[k][first];
        if (n == g_trap_n[k])
            continue;
        if (!n) { /* back to the marker (the line of the hit says what was written): a later hit is logged as a first one again */
            g_trap_n[k] = 0;
            continue;
        }
        for (w = first; w < WLAN_TRAP_WORDS && shown < 6; w++) {
            if (g_scratch[k][w] == wlan_trap_word(k, w))
                continue;
            len += cat(words + len, sizeof words - (u32)len, " +0x%x=0x%08x", w * 4, g_scratch[k][w]);
            shown++;
        }
        if (!g_trap_n[k]) {
            if (!g_log->trap_first_ms)
                g_log->trap_first_ms = (u32)ms + 1;
            pol(0, "+%lu ms: TRAP scratch %u (%s) HIT: %u words differ from the marker, first at page offset 0x%x (IOVA[13:0]): 0x%08x -> 0x%08x; words:%s; bt exec_stage %u ipc_status %u cmd/sts 0x%08x, port+0x100 0x%08x, dart err 0x%08x\n",
                ms, k, where[k], n, first * 4, wlan_trap_word(k, first), g_scratch[k][first], words, g_pv[WLAN_BOOT_PV_BT_STAGE], g_pv[WLAN_BOOT_PV_BT_IPC],
                g_pv[WLAN_BOOT_PV_BT_STS], g_pv[WLAN_BOOT_PV_PORT100], g_pv[WLAN_BOOT_PV_DART100]);
        } else
            pol(POLL_KEEP, "+%lu ms: TRAP scratch %u: %u words differ now (was %u), first at page offset 0x%x:%s\n", ms, k, n, g_trap_n[k], first * 4, words);
        g_trap_n[k] = n;
    }
}

/* WLAN_S3_ZALIAS=1: the zero page against zeros (cleaned and invalidated first). The first change is logged with the in-page offset (IOVA[13:0] of the write) */
static void zalias_check(u64 ms)
{
    u32 n = 0, first = 0;

    dc_civac_range(g_scratch[0], PAGE);
    for (u32 i = 0; i < WLAN_TRAP_WORDS; i++)
        if (g_scratch[0][i] && !n++)
            first = i;
    g_log->trap_n[0] = n;
    g_log->trap_off[0] = first * 4;
    g_log->trap_val[0] = g_scratch[0][first];
    if (n == g_trap_n[0])
        return;
    if (!g_log->trap_first_ms)
        g_log->trap_first_ms = (u32)ms + 1;
    pol(0, "+%lu ms: ZALIAS zero page written: %u words, first +0x%x = 0x%08x; bt exec_stage %u ipc_status %u cmd/sts 0x%08x, port+0x100 0x%08x, dart err 0x%08x\n", ms, n,
        first * 4, g_scratch[0][first], g_pv[WLAN_BOOT_PV_BT_STAGE], g_pv[WLAN_BOOT_PV_BT_IPC], g_pv[WLAN_BOOT_PV_BT_STS], g_pv[WLAN_BOOT_PV_PORT100], g_pv[WLAN_BOOT_PV_DART100]);
    g_trap_n[0] = n;
}

/* g_lock held, the hand-over done */
/* bt10: the context info the guest's driver gave the function (BAR0 + 4/8, read while the function is in its os stage with ipc_status 1 or 2) and what lies there in
 * the guest's RAM: the head of the context, the 16-byte peripheral info the module writes when it has fetched the context, the first index words */
static u64 g_ctx_dev;
static u32 g_ctx_said;

static void ctx_say(u64 ms, const char *why)
{
    u64 pa = g_ctx_dev + WLAN_BOOT_DMA_OFFSET;
    u32 w[10] = {0};

    if (g_ctx_said >= 6)
        return;
    g_ctx_said++;
    if (!g_ctx_dev || pa < g_win_base || pa + 0x80 > g_win_base + g_win_size) {
        pol(POLL_KEEP, "+%lu ms: %s: context address 0x%lx (not the guest's RAM)\n", ms, why, g_ctx_dev);
        return;
    }
    dc_civac_range((void *)(uintptr_t)(pa & ~0x3full), 0xc0);
    for (u32 i = 0; i < 4; i++) {
        w[i] = read32(pa + 4 * i);
        w[4 + i] = read32(pa + 0x68 + 4 * i);
    }
    w[8] = read32(pa + 0x78);
    w[9] = read32(pa + 0x7c);
    pol(POLL_KEEP, "+%lu ms: %s: context at device 0x%lx: %08x %08x %08x %08x, peripheral info %08x %08x %08x %08x, index words %08x %08x\n", ms, why, g_ctx_dev,
        w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9]);
}

static void ctx_watch(u64 ms, u32 stage_was, u32 ipc_was)
{
    u32 stage = g_pv[WLAN_BOOT_PV_BT_STAGE], ipc = g_pv[WLAN_BOOT_PV_BT_IPC], lo = 0, hi = 0;

    if (!g_ctx_dev && stage == 2 && ipc >= 1 && ipc <= 2 && prd(B_BT + 0x04, &lo) && prd(B_BT + 0x08, &hi) && (lo | hi)) { /* read until it is there, not after */
        g_ctx_dev = (u64)hi << 32 | lo;
        ctx_say(ms, "context address written");
    }
    if (stage != stage_was)
        ctx_say(ms, "exec_stage changed");
    else if (ipc != ipc_was && ipc == 2)
        ctx_say(ms, "ipc_status 2");
}

#ifdef WLAN_FN1_RESET
/* ---- the reset of the Wi-Fi function on the guest's request (wlan_fnrst.h): g_lock held, a step per tick ---- */
static struct wlan_fnrst g_rst;
static u32 g_rst_count;
static u64 g_rst_due_us;
#define RST_SLICE 0x20000u /* of the working copy per step: 128 KiB, far below a millisecond */
#define RST_TICK_US 2000u

/* The function is being reset, or its last reset failed: nothing but the reset's own (guarded) steps touches it, because an unanswered access may be a fault. The guest
 * sees its saved id meanwhile, and its driver leaves the registers alone until a reset is done (obwlan.cpp, barDead). */
static bool fn1_shut(void)
{
    return wlan_fnrst_busy(&g_rst) || g_rst.step == WLAN_FNRST_FAILED;
}
static u32 rst_cfg_rd(void *ctx, u32 reg)
{
    u32 v = 0;

    (void)ctx;
    return prd(g_ecam + 0x101000 + reg, &v) ? v : ~0u;
}
static void rst_cfg_wr(void *ctx, u32 reg, u32 val)
{
    u64 esr = 0;

    (void)ctx;
    (void)io_wr32(NULL, g_ecam + 0x101000 + reg, val, &esr);
}
/* first the address, the command register and the MSI capability as fn1_up set them (the port, the streams and the RID2SID slot are not the function's and stay), then the
 * working copy in slices, then the hand-over words that start the firmware */
static bool rst_restore(void *ctx, u32 part)
{
    u32 c = g_fn1_msi, at;

    if (part == 0) {
        rst_cfg_wr(ctx, 0x10, BAR0_WIFI);
        rst_cfg_wr(ctx, 0x14, 0);
        rst_cfg_wr(ctx, 0x04, (rst_cfg_rd(ctx, 0x04) & 0xffff) | 0x6);
        if (g_msi_ok && c) {
            u32 ctl = rst_cfg_rd(ctx, c), mmc = (ctl >> 17) & 7;

            rst_cfg_wr(ctx, c + 4, (u32)g_msi_db);
            rst_cfg_wr(ctx, c + 8, ctl & 0x00800000u ? (u32)(g_msi_db >> 32) : (MSI_REAL ? MSI_WIFI_POOL : 0));
            if (ctl & 0x00800000u)
                rst_cfg_wr(ctx, c + 12, MSI_REAL ? MSI_WIFI_POOL : 0);
            rst_cfg_wr(ctx, c, (ctl & ~0x00700000u) | (mmc > 4 ? 4 : mmc) << 20 | 0x00010000u);
        }
        return true;
    }
    at = (part - 1) * RST_SLICE;
    if (at < g_ww_len) {
        u32 n = g_ww_len - at < RST_SLICE ? g_ww_len - at : RST_SLICE;

        dc_civac_range(H(H_SEC + g_ww_off + at), n);
        memcpy(H(g_wwc_off + at), H(H_SEC + g_ww_off + at), n);
        dc_civac_range(H(g_wwc_off + at), n);
        sysop("dsb sy");
        return true;
    }
    rst_cfg_wr(ctx, 0xf88, (u32)IO_WWC);
    rst_cfg_wr(ctx, 0xf8c, 0);
    rst_cfg_wr(ctx, 0xf90, g_ww_len);
    return false;
}
static bool rst_stage(void *ctx, u32 *exec, u32 *ipc)
{
    (void)ctx;
    if (!prd(B_WIFI + 0x08, exec))
        return false;
    return *exec != 2 || prd(B_WIFI + 0x0c, ipc);
}
static const struct wlan_fnrst_ops g_rst_ops = {rst_cfg_rd, rst_cfg_wr, rst_restore, rst_stage, NULL};

/* the control dword the guest reads: the last four bytes of the vendor capability (vcfg1_init) */
static void rst_show(void)
{
    u32 v = wlan_fnrst_ctl(&g_rst, g_rst_count);

    memcpy(g_vcfg1.vs + 21, &v, 4);
}
static void rst_request(void)
{
    if (!g_fn1_exp || !g_ww_len || wlan_fnrst_busy(&g_rst)) {
        say("wlan-boot: wifi reset request not taken (pcie cap 0x%x, step %u)\n", g_fn1_exp, g_rst.step);
        return;
    }
    if (rst_cfg_rd(NULL, 0x00) == WLAN_FNRST_ID) { /* after a reset that failed the words from before it stay */
        g_fn1_id[0] = WLAN_FNRST_ID;
        g_fn1_id[1] = rst_cfg_rd(NULL, 0x08);
        g_fn1_id[2] = rst_cfg_rd(NULL, 0x2c);
    }
    say("wlan-boot: wifi reset %u asked for at +%lu ms: devcap 0x%08x devctl/sta 0x%08x, cfg 0xf80 0x%x\n", g_rst_count + 1, ticks_to_msecs(get_ticks() - g_t_up),
        rst_cfg_rd(NULL, g_fn1_exp + 4), rst_cfg_rd(NULL, g_fn1_exp + 8), rst_cfg_rd(NULL, 0xf80));
    wlan_fnrst_begin(&g_rst, g_fn1_exp, ticks_to_msecs(get_ticks()));
    __atomic_store_n(&g_rst_due_us, 1, __ATOMIC_RELEASE);
    rst_show();
}
/* the guest writes the control dword, at once or in pieces: what counts is the whole word */
static void rst_write(u32 at, u32 size, u32 val)
{
    static u32 word;
    u32 m = size >= 4 ? ~0u : ((1u << (8 * size)) - 1) << (8 * at);

    word = (word & ~m) | ((val << (8 * at)) & m);
    if (word != WLAN_FNRST_CTL_REQ)
        return;
    word = 0;
    rst_request();
}
static void rst_tick(u64 now_us)
{
    u64 ms = ticks_to_msecs(get_ticks());
    u32 was = g_rst.step, step = wlan_fnrst_step(&g_rst, &g_rst_ops, ms);

    if (step != was)
        say("wlan-boot: wifi reset: step %u -> %u at %lu ms, cfg 0xf80 0x%x id 0x%08x exec_stage 0x%x ipc_status 0x%x\n", was, step, ms - g_rst.t0, g_rst.f80, g_rst.id, g_rst.exec,
            g_rst.ipc);
    if (!wlan_fnrst_busy(&g_rst)) {
        g_rst_count++;
        say("wlan-boot: wifi reset %u %s after %lu ms\n", g_rst_count, step == WLAN_FNRST_DONE ? "done" : "FAILED", ms - g_rst.t0);
        __atomic_store_n(&g_rst_due_us, 0, __ATOMIC_RELEASE);
        if (g_log)
            dc_civac_range(g_log, sizeof(*g_log) + g_log->len + 1);
    } else
        __atomic_store_n(&g_rst_due_us, now_us + RST_TICK_US, __ATOMIC_RELEASE);
    rst_show();
}
#endif

static void poll_once(u64 now_us)
{
    u64 ms = (now_us - g_t_up_us) / 1000;
    bool link = read32(g_port + 0x208) & 1, tok = tbl_check(ms), first = !g_pv_valid;
    u32 stage_was = g_pv[WLAN_BOOT_PV_BT_STAGE], ipc_was = g_pv[WLAN_BOOT_PV_BT_IPC];

#ifdef WLAN_MSI_PROBE
    msi_probe_poll(ms);
#endif
    if (link != g_pv_link) {
        pol(0, "+%lu ms: root port link %s\n", ms, link ? "up" : "DOWN");
        g_pv_link = link;
    }
    for (u32 i = 0; i < WLAN_BOOT_PV_N; i++) {
        u32 v = 0;

        if ((g_pv_dead >> i & 1) || (pv_device_side(i) && !link) || (i == WLAN_BOOT_PV_BT_IPC && g_pv[WLAN_BOOT_PV_BT_STAGE] != 2))
            continue;
#ifdef WLAN_FN1_RESET
        if (i == WLAN_BOOT_PV_F80_1 && fn1_shut())
            continue;
#endif
        if (!prd(pv_pa(i), &v)) {
            g_pv_dead |= 1u << i;
            pol(0, "+%lu ms: read of 0x%lx (value %u) faulted: not read again\n", ms, pv_pa(i), i);
            continue;
        }
        if (!first && v != g_pv[i])
            pv_change(i, ms, g_pv[i], v, tok);
        g_pv[i] = v;
    }
    if (S3_TRAP)
        trap_check(ms);
    if (S3_ZALIAS)
        zalias_check(ms);
    if (!first && link)
        ctx_watch(ms, stage_was, ipc_was);
    if (first) {
        g_pv_valid = true;
        pol(0, "+%lu ms: first poll: bt exec_stage %u ipc_status %u, ctl exec_stage %u, cfg 0xf80 0x%x 0x%x 0x%x, port+0x100 0x%08x, dart err 0x%08x 0x%08x 0x%08x, bt cmd/sts 0x%08x, %s\n",
            ms, g_pv[0], g_pv[1], g_pv[2], g_pv[3], g_pv[4], g_pv[5], g_pv[6], g_pv[7], g_pv[8], g_pv[9], g_pv[WLAN_BOOT_PV_BT_STS],
            tok ? "tables intact" : "TABLES CHANGED");
    }
    g_log->polls++;
    g_log->poll_ms = (u32)ms;
    g_log->poll_skips = __atomic_load_n(&g_poll_skips, __ATOMIC_RELAXED);
    g_log->pv_dead = g_pv_dead;
    memcpy(g_log->pv, g_pv, sizeof g_pv);
    dc_civac_range(g_log, sizeof(*g_log));
    g_poll_due_us = now_us + (now_us - g_t_up_us < POLL_FAST_FOR_US ? POLL_FAST_US : POLL_SLOW_US);
}

void wlan_boot_poll(u64 now_us)
{
    msi_trial(TRIAL_TICK);
#ifdef WLAN_FN1_RESET
    {
        u64 due = __atomic_load_n(&g_rst_due_us, __ATOMIC_ACQUIRE);

        if (due && now_us >= due && spin_trylock(&g_lock)) {
            if (g_rst_due_us && now_us >= g_rst_due_us)
                rst_tick(now_us);
            spin_unlock(&g_lock);
        }
    }
#endif
    if (!__atomic_load_n(&g_poll_on, __ATOMIC_ACQUIRE) || now_us < __atomic_load_n(&g_poll_due_us, __ATOMIC_RELAXED))
        return;
    if (!spin_trylock(&g_lock)) {
        __atomic_fetch_add(&g_poll_skips, 1, __ATOMIC_RELAXED);
        return;
    }
    if (now_us >= g_poll_due_us)
        poll_once(now_us);
    spin_unlock(&g_lock);
}

/* The firmware as the module will get it (installer plan 5.2, D3): the guest's blob is copied into the EL2-held block first, so no later write by the guest
 * (another vCPU, a DMA master) can change what is checked; everything after this reads the copy, never the guest's pages. 0: the copy could not be made. */
static u64 fw_copy_in(u64 pa, u64 len)
{
    u8 *dst;

    if (!g_held || !g_fw_off || len > IO_BLOB_MAX)
        return 0;
    dst = g_held + g_fw_off;
    dc_civac_range((void *)(uintptr_t)pa, (len + 0x3fff) & ~0x3fffull); /* the guest's cached writes reach memory before EL2 reads them */
    memcpy(dst, (const void *)(uintptr_t)pa, len);
    dc_civac_range(dst, len);
    return HP(g_fw_off);
}

/* The copy is zeroed when the load has ended, whatever came out of it: the held block stays EL2's (the exit path is a stage-2 map back, listed in the 5.2 report). */
static void fw_copy_out(void)
{
    if (!g_held || !g_fw_off)
        return;
    memset(g_held + g_fw_off, 0, FW_COPY_SIZE);
    dc_civac_range(g_held + g_fw_off, FW_COPY_SIZE);
}

/* The pin policy on the copy (cpa, len): true when the module may boot from it. The slot is the boot's authoritative one (measured, or the parent's); `fw ok` needs the pin.
 * The release profile accepts nothing else. A gate (test) image with no slot or a slot without a pin may load an unpinned blob (the monitor path of the sideload runs): the line
 * says so (`fw gate unpinned`); a pin that is there but does not match is refused in every profile. */
static bool fw_policy(u64 cpa, u64 len, const char **why)
{
    const struct obslot_view *s = obslot_boot_n1_view(); /* obslot_boot_get() unless OB_SIDELOAD_OWN_PIN (obslot_boot.h): then the parent's slot with the own slot's pin */
    u8 esp[16], sha[32];
    int rc;

    *why = "";
    rc = fwpin_check(s, (const u8 *)(uintptr_t)cpa, len, why);
    if (rc == FWPIN_OK && obslot_boot_hw_window_esp(esp)) /* a window opened: it must be on the slot's ESP; no window: the slot's esp_guid alone names the file system */
        rc = fwpin_esp(s, esp, why);
    if (rc == FWPIN_OK) {
#if OB_SIDELOAD_OWN_PIN
        if (obslot_boot_n1_own()) { /* a development image's own pin: not the installed-object gate line (hw-run --require-fw-gates does not take it) */
            say("wlan: fw ok src=esp pin=own-slot sha=%02x%02x%02x%02x\n", s->n1_sha256[0], s->n1_sha256[1], s->n1_sha256[2], s->n1_sha256[3]);
            return true;
        }
#endif
        say("wlan: fw ok src=esp pin=slot sha=%02x%02x%02x%02x\n", s->n1_sha256[0], s->n1_sha256[1], s->n1_sha256[2], s->n1_sha256[3]);
        return true;
    }
#ifndef OB_RELEASE_PROFILE
    if (rc == FWPIN_NO_SLOT || rc == FWPIN_NO_PIN) {
        sha256((const u8 *)(uintptr_t)cpa, len, sha);
        say("wlan: fw gate unpinned src=monitor sha=%02x%02x%02x%02x\n", sha[0], sha[1], sha[2], sha[3]);
        return true;
    }
#endif
    (void)sha;
    say("wlan: fw refused %s\n", *why);
    return false;
}

s64 wlan_boot_fw(u64 pa, u64 len, u64 frame)
{
    u64 t0 = get_ticks();
    s64 rc;
    u32 fw_base, fw_count;
    int rep;

    spin_lock(&g_lock);
    if (g_called) {
        spin_unlock(&g_lock);
        return WLAN_BOOT_E_AGAIN;
    }
    g_called = true;
    rep = wlan_msi_frame_report(&g_frame, frame, &fw_base, &fw_count);
    if (rep == WLAN_MSI_REP_UNTAGGED)
        say("wlan-boot: the firmware did not report its MADT MSI frame (older firmware): not compared with SPIs %u+%u\n", g_frame.spi_base, g_frame.spi_count);
    if (rep == WLAN_MSI_REP_MISMATCH) {
        say("wlan-boot: MSI frame mismatch: firmware MADT SPIs %u+%u, EL2 serves %u+%u: hand-over refused (no Wi-Fi/Bluetooth this boot; build the FD and the image from one tree)\n",
            fw_base, fw_count, g_frame.spi_base, g_frame.spi_count);
        rc = WLAN_BOOT_E_FRAME;
        g_state = WLAN_BOOT_ST_FAILED;
    } else if (g_state != WLAN_BOOT_ST_ROM || !g_unmapped) {
        say("wlan-boot: firmware hand-over refused: state %u\n", g_state);
        rc = WLAN_BOOT_E_OFF;
    } else if ((pa & 0x3fff) || len < 0x4000 || len > IO_BLOB_MAX || pa < g_win_base || pa + ((len + 0x3fff) & ~0x3fffull) > g_win_base + g_win_size) {
        say("wlan-boot: blob [%lx, +%lx) is not 16 KiB aligned guest RAM\n", pa, len);
        rc = WLAN_BOOT_E_ARGS;
    } else {
        const char *why;
        u64 cpa = fw_copy_in(pa, len);

        g_guard = false;
        g_stop = false;
        if (!cpa) {
            say("wlan: fw refused no-copy\n");
            rc = WLAN_BOOT_E_PIN;
        } else if (!fw_policy(cpa, len, &why)) {
            rc = WLAN_BOOT_E_PIN;
        } else {
            rc = boot(cpa, len);
        }
        fw_copy_out();
        g_state = rc == WLAN_BOOT_OK ? WLAN_BOOT_ST_UP : WLAN_BOOT_ST_FAILED;
        g_t_up = get_ticks();
        g_stage_seen = 2;
        if (rc == WLAN_BOOT_OK) { /* the diagnostics: the tables as they are now, then the poll */
            g_t_up_us = ticks_to_usecs(g_t_up);
            tbl_snapshot();
            g_poll_due_us = g_t_up_us + POLL_FAST_US;
            __atomic_store_n(&g_poll_on, true, __ATOMIC_RELEASE);
        }
    }
    say("wlan-boot: hand-over rc %ld in %lu ms\n", rc, ticks_to_msecs(get_ticks() - t0));
#ifdef WLAN_REENUM_RETRY
    reenum_report(rc);
#endif
    if (g_log) {
        g_log->state = g_state;
        dc_civac_range(g_log, sizeof(*g_log) + g_log->len + 1);
    }
    spin_unlock(&g_lock);
    return rc;
}

/* ---- the guest's ECAM window ---- */

static struct wlan_vcfg g_vcfg;
static bool g_vcfg_init;
static u32 g_cmd_logged, g_note_logged;
#define CMD_LOG_MAX 48u
#define NOTE_LOG_MAX 64u

/* the Bluetooth function's exec_stage, read on each guest ECAM access (g_lock held, module up): a change is logged with the time since the
 * hand-over, so the log shows what the guest did around an abort (exec_stage 3) */
static u32 bt_stage(void)
{
    u64 v = 0xdead, esr = 0;

    return io_rd(NULL, B_BT + 0x18, 4, &v, &esr) ? 0xdead : (u32)v; /* guarded: a function with memory decode off faults (run wlan2-k9) */
}

static void stage_watch(const char *what)
{
    u32 st = bt_stage();

    if (st == g_stage_seen)
        return;
    say("wlan-boot: bt exec_stage %u -> %u at +%lu ms (%s); dart err 0x%08x addr 0x%08x:%08x, port int 0x%08x, msi fwd %u\n", g_stage_seen, st,
        ticks_to_msecs(get_ticks() - g_t_up), what, rd(g_dart + 0x100), rd(g_dart + 0x174), rd(g_dart + 0x170), rd(g_port + 0x100), g_msi_fwd);
    g_stage_seen = st;
}

static u32 cfg_rd(void *ctx, u32 reg)
{
    (void)ctx;
    return read32(g_ecam + 0x102000 + reg);
}

static void cfg_wr(void *ctx, u32 reg, u32 val)
{
    (void)ctx;
    write32(g_ecam + 0x102000 + reg, val);
    sysop("dsb sy");
}

static void msi_changed(void *ctx, bool en, u64 addr, u16 data)
{
    (void)ctx;
    msi_program(en, addr, data);
}

/* the guest's GICv2m frame (g_lock held): TYPER, IIDR, SETSPI_NS */
static void frame_access(struct el2_frame *f, const struct el2_mmio_access *acc, u32 off)
{
    u32 spi;

    if (acc->size != 4 || (off & 3)) {
        if (!acc->write && acc->rt != 31)
            f->x[acc->rt] = 0;
        return;
    }
    if (!acc->write) {
        if (acc->rt != 31)
            f->x[acc->rt] = wlan_msi_frame_read(&g_frame, off);
        return;
    }
    spi = wlan_msi_frame_write(&g_frame, off, acc->rt == 31 ? 0 : (u32)f->x[acc->rt]);
    if (spi) {
        g_msi_setspi++;
        el2_vgic_spi_pulse_now(spi);
        msi_log();
    }
}

/* every guest write outside the command dword and BAR0, with the time since the hand-over and whether it reached the function (wlan_vcfg.h) */
static void vcfg_note(void *ctx, u32 off, u32 size, u32 val, bool forwarded)
{
    (void)ctx;
    if (g_note_logged >= NOTE_LOG_MAX)
        return;
    g_note_logged++;
    say("wlan-boot: guest config write off 0x%03x size %u val 0x%x %s at +%lu ms\n", off, size, val, forwarded ? "forwarded" : "not forwarded",
        ticks_to_msecs(get_ticks() - g_t_up));
}

static const struct wlan_vcfg_ops g_ops = {cfg_rd, cfg_wr, msi_changed, vcfg_note, NULL};

/* WLAN_FN1: the Wi-Fi function as device 00:01.0 */
static struct wlan_vcfg g_vcfg1;

static u32 cfg_rd1(void *ctx, u32 reg)
{
    (void)ctx;
#ifdef WLAN_FN1_RESET
    if (fn1_shut()) /* it does not look gone to Windows */
        return reg == 0x00 ? g_fn1_id[0] : reg == 0x08 ? g_fn1_id[1] : reg == 0x2c ? g_fn1_id[2] : reg == 0x04 ? 0x00100006u : 0;
#endif
    return read32(g_ecam + 0x101000 + reg);
}

static void cfg_wr1(void *ctx, u32 reg, u32 val)
{
    (void)ctx;
#ifdef WLAN_FN1_RESET
    if (fn1_shut())
        return;
#endif
    write32(g_ecam + 0x101000 + reg, val);
    sysop("dsb sy");
}

static void msi_changed1(void *ctx, bool en, u64 addr, u16 data)
{
    (void)ctx;
    msi_program1(en, addr, data);
}

static const struct wlan_vcfg_ops g_ops1 = {cfg_rd1, cfg_wr1, msi_changed1, vcfg_note, NULL};

/* the vendor capability of 00:01.0 (wlan_vcfg.h): version 1, 'OBWL', the DMA offset, the machine's Wi-Fi address (ADT /chosen mac-address-wifi0), flags bit 0 =
 * the address is there. The device has no ACPI node, so this is where its driver reads what the Bluetooth one takes from _DSD. */
static void vcfg1_init(void)
{
    int ch = adt_path_offset(adt, "/chosen");
    u64 off = WLAN_BOOT_DMA_OFFSET;
    u32 l = 0;
    const void *p = ch < 0 ? NULL : adt_getprop(adt, ch, "mac-address-wifi0", &l);
    u8 *vs = g_vcfg1.vs;

    wlan_vcfg_init(&g_vcfg1, WLAN_BOOT_BAR1_IPA, WLAN_BOOT_BAR_SIZE);
    g_vcfg1.dev = 1;
    g_vcfg1.cmd_hold = 0x0006;
    g_vcfg1.msi_shown = g_msi_ok && g_fn1_msi;
    g_vcfg1.msi_mmc = MSI_REAL ? 4 : 0; /* sixteen messages, as the device has: one per ring vector of the firmware (obwlan connects them) */
    vs[0] = 1;
    memcpy(vs + 1, "OBWL", 4);
    memcpy(vs + 5, &off, 8);
    if (p && l >= 6) {
        memcpy(vs + 13, p, 6);
        vs[19] = 1;
    }
    g_vcfg1.vs_len = 20;
#ifdef WLAN_FN1_RESET
    if (g_fn1_exp && g_ww_len) {
        vs[19] |= 2; /* flags bit 1: the dword at +0x18 of the capability takes a reset request and shows its state (wlan_fnrst.h) */
        g_vcfg1.vs_len = 25;
        rst_show();
    }
#endif
}

/* ---- WLAN_BAR_SEQ: the guest's BAR0 accesses go through EL2 ---- */

static const volatile u32 g_bs_mode = WLAN_BAR_SEQ;
static u32 g_bs_reg[5];  /* what the guest wrote to 0x04 .. 0x14 (context lo/hi, window lo/hi/size) */
static bool g_bs_held;   /* the guest wrote ipc_control 1 and EL2 has not sent it yet */
static u32 g_bs_lines, g_bs_last[2] = {~0u, ~0u}, g_bs_reads, g_bs_writes;
#define BS_LINES 96u

static bool bs_rd(u32 off, u32 *v)
{
    return prd(B_BT + off, v);
}

static void bs_wr(u32 off, u32 v)
{
    u64 esr = 0;

    if (io_wr32(NULL, B_BT + off, v, &esr))
        say("bar: write 0x%x = 0x%x faulted\n", off, v);
}

static void __attribute__((format(printf, 1, 2))) bs_say(const char *fmt, ...)
{
    va_list ap;
    char line[160];

    if (g_bs_lines >= BS_LINES)
        return;
    g_bs_lines++;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    say("bar +%lu us: %s\n", ticks_to_usecs(get_ticks() - g_t_up), line);
}

/* the start as the EL2 probe (wlan_up.c cmd_fn) and obbt v1 made it: control 1, status 1, window, context address, control 2, nothing in between */
#define BS_CTX_OFF (H_WC + 0x180000ull) /* bit 3: EL2's own context info in the spare end of the working copy's block, device address IO_WC + 0x180000 (below 4 GiB) */
#define BS_CTX_IO (IO_WC + 0x180000ull)

static void bs_own_ctx(void)
{
    u8 *c = H(BS_CTX_OFF);
    u64 io = BS_CTX_IO;

    memset(c, 0, 0x40000);
    *(u16 *)(c + 0x00) = 0x300;
    *(u16 *)(c + 0x02) = 0x68;
    *(u64 *)(c + 0x08) = io + 0x68;
    *(u64 *)(c + 0x10) = io + 0x78;
    *(u64 *)(c + 0x18) = io + 0x7a;
    *(u64 *)(c + 0x20) = io + 0x9a;
    *(u64 *)(c + 0x28) = io + 0x9c;
    *(u16 *)(c + 0x30) = 1;
    *(u16 *)(c + 0x32) = 16;
    memcpy(c + 0x34, &(u64){io + 0x2000}, 8);
    memcpy(c + 0x3c, &(u64){io + 0x1000}, 8);
    *(u16 *)(c + 0x44) = 16;
    *(u16 *)(c + 0x46) = 16;
    *(u16 *)(c + 0x4a) = 0xffff;
    c[0x53] = 4;
    dc_civac_range(c, 0x40000);
    sysop("dsb sy");
    g_bs_reg[0] = (u32)io;
    g_bs_reg[1] = (u32)(io >> 32);
}

static void bs_start(void)
{
    u32 v = 0, us = 0, ex = 0;

    if (g_bs_mode & 8)
        bs_own_ctx();
    if (g_bs_mode & 16) { /* the function's MSI as the EL2 probe had it: into the held MSI page (stream 3 maps it with WLAN_S3_SUPER), data 0x4d52 */
        u64 F2 = g_ecam + 0x102000;

        write32(F2 + 0x54, (u32)IO_CTL_MSI + 0x20);
        write32(F2 + 0x58, 0);
        write32(F2 + 0x5c, 0x4d52);
        write32(F2 + 0x50, read32(F2 + 0x50) | 0x00010000);
        sysop("dsb sy");
        bs_say("EL2 start: MSI on, cap 0x%08x address 0x%08x", read32(F2 + 0x50), read32(F2 + 0x54));
    }
    bs_wr(0x107c, 1);
    while (us < 2000000 && bs_rd(0x00, &v) && v == 0) {
        udelay(100);
        us += 100;
    }
    bs_say("EL2 start: control 1, ipc_status %u after %u us", v, us);
    if (v != 1)
        return;
    bs_wr(0x0c, g_bs_reg[2]);
    bs_wr(0x10, g_bs_reg[3]);
    bs_wr(0x14, g_bs_reg[4]);
    bs_wr(0x04, g_bs_reg[0]);
    bs_wr(0x08, g_bs_reg[1]);
    bs_wr(0x107c, 2);
    for (us = 0; us < 100000 && bs_rd(0x18, &ex) && ex == 2 && bs_rd(0x00, &v) && v == 1; us += 100)
        udelay(100);
    bs_say("EL2 start: window 0x%x 0x%x 0x%x context 0x%x 0x%x, control 2: ipc_status %u exec_stage %u after %u us", g_bs_reg[2], g_bs_reg[3], g_bs_reg[4],
           g_bs_reg[0], g_bs_reg[1], v, ex, us);
    if (g_bs_mode & 8) {
        const u32 *c = (const u32 *)H(BS_CTX_OFF);

        dc_civac_range(H(BS_CTX_OFF), 0x4000);
        bs_say("EL2 start: own context: peripheral info %08x %08x %08x %08x, index words %08x %08x", c[26], c[27], c[28], c[29], c[30], c[31]);
    }
    if (g_bs_mode & 16) {
        const u32 *m = (const u32 *)H(H_CTL_MSI);

        dc_civac_range(H(H_CTL_MSI), 0x40);
        bs_say("EL2 start: msi page %08x %08x .. +0x20: %08x %08x", m[0], m[1], m[8], m[9]);
    }
}

static int bar_access(struct el2_frame *f, const struct el2_mmio_access *acc, u32 off)
{
    bool reg = off >= 0x04 && off <= 0x14 && !(off & 3);
    u32 v = 0, st = 0;

    if (acc->size != 4)
        return EL2_VGIC_GUEST_FAULT;
    spin_lock(&g_lock);
    if (acc->write) {
        v = acc->rt == 31 ? 0 : (u32)f->x[acc->rt];
        g_bs_writes++;
        if (reg) {
            bool fwd = !(g_bs_mode & 4) && (!(g_bs_mode & 1) || (bs_rd(0x00, &st) && st != 0));

            g_bs_reg[(off - 4) / 4] = v;
            if (fwd)
                bs_wr(off, v);
            bs_say("wr 0x%02x = 0x%08x%s", off, v, fwd ? "" : " (kept)");
        } else if (off == 0x107c && v == 1 && (g_bs_mode & 4)) {
            g_bs_held = true;
            bs_say("wr ipc_control = 1 (held)");
        } else if (off == 0x107c && v == 2 && g_bs_held) {
            bs_say("wr ipc_control = 2: EL2 makes the start");
            bs_start();
            g_bs_held = false;
        } else {
            bs_wr(off, v);
            bs_say("wr 0x%04x = 0x%08x", off, v);
        }
    } else {
        g_bs_reads++;
        if (off == 0x00 && g_bs_held)
            v = 1;
        else if (reg && (g_bs_mode & 2))
            v = g_bs_reg[(off - 4) / 4];
        else if (!bs_rd(off, &v))
            v = ~0u;
        if (off == 0x00 || off == 0x18) { /* polled: only the changes */
            u32 k = off == 0x18;

            if (v != g_bs_last[k]) {
                bs_say("rd %s = %u (was %u)", k ? "exec_stage" : "ipc_status", v, g_bs_last[k]);
                g_bs_last[k] = v;
            }
        } else
            bs_say("rd 0x%04x = 0x%08x", off, v);
        if (acc->rt != 31)
            f->x[acc->rt] = el2_mmio_extend(v, acc->size, acc->sign_extend, acc->wide);
    }
    if (g_log)
        dc_civac_range(g_log, sizeof(*g_log) + g_log->len + 1);
    spin_unlock(&g_lock);
    f->elr = el2_resume_elr(f->esr, f->elr);
    return EL2_VGIC_EMULATED;
}

int wlan_boot_handle_dabort(struct el2_frame *f)
{
    struct el2_mmio_access acc;
    u64 ipa, val;
    u32 v;

    if (!el2_mmio_decode(f->esr, &acc))
        return EL2_VGIC_NOT_MINE;
    if (!el2_abort_ipa(f, &ipa))
        return EL2_VGIC_GUEST_FAULT;
    if (wlan_boot_bar_ipa(ipa))
        return bar_access(f, &acc, (u32)(ipa - WLAN_BOOT_BAR_IPA));
    if (ipa >= g_frame.base && ipa < g_frame.base + WLAN_MSI_FRAME_SIZE) {
        spin_lock(&g_lock);
        frame_access(f, &acc, (u32)(ipa - g_frame.base));
        spin_unlock(&g_lock);
        f->elr = el2_resume_elr(f->esr, f->elr);
        return EL2_VGIC_EMULATED;
    }
    if (ipa < WLAN_BOOT_ECAM_IPA || ipa >= WLAN_BOOT_ECAM_IPA + WLAN_BOOT_ECAM_SIZE)
        return EL2_VGIC_NOT_MINE;
    spin_lock(&g_lock);
    if (!g_vcfg_init) {
        wlan_vcfg_init(&g_vcfg, WLAN_BOOT_BAR_IPA, WLAN_BOOT_BAR_SIZE);
        g_vcfg.cmd_hold = 0x0006; /* memory space and bus master: the module pages its working copy by DMA (wlan_vcfg.h) */
        g_vcfg.msi_shown = g_msi_ok;
        g_vcfg_init = true;
    }
    if (g_fn1_up && !g_vcfg1.vs_len)
        vcfg1_init();
    if (g_fn1_up && g_state == WLAN_BOOT_ST_UP && ((ipa - WLAN_BOOT_ECAM_IPA) >> 12) == 0x08 && (read32(g_port + 0x208) & 1)) {
        /* device 1, function 0: the Wi-Fi function. The counters and the command log below are the Bluetooth device's. */
        static u32 logged;

        if (acc.write) {
            val = acc.rt == 31 ? 0 : f->x[acc.rt];
#ifdef WLAN_FN1_RESET
            u32 o = (u32)(ipa - WLAN_BOOT_ECAM_IPA) & 0xfff;

            if (o >= WLAN_VCFG_VS_CAP + 0x18 && o < WLAN_VCFG_VS_CAP + 0x1c && acc.size <= 4 && !(o & (acc.size - 1)) && g_vcfg1.vs_len == 25)
                rst_write(o & 3, acc.size, (u32)val);
            else
#endif
            wlan_vcfg_write(&g_vcfg1, &g_ops1, ipa - WLAN_BOOT_ECAM_IPA, acc.size, (u32)val);
            if ((((ipa - WLAN_BOOT_ECAM_IPA) & 0xffc) == 0x04 || ((ipa - WLAN_BOOT_ECAM_IPA) & 0xff0) == 0x10) && logged < 24) {
                logged++;
                say("wlan-boot: wifi guest write off 0x%03x val 0x%x size %u at +%lu ms: real cmd 0x%08x, bar %s\n", (u32)(ipa - WLAN_BOOT_ECAM_IPA) & 0xfff, (u32)val,
                    acc.size, ticks_to_msecs(get_ticks() - g_t_up), cfg_rd1(NULL, 0x04), wlan_vcfg_bar_home(&g_vcfg1) ? "home" : "MOVED");
                if (g_log)
                    dc_civac_range(g_log, sizeof(*g_log) + g_log->len + 1);
            }
        } else {
            v = wlan_vcfg_read(&g_vcfg1, &g_ops1, ipa - WLAN_BOOT_ECAM_IPA, acc.size);
            if (acc.rt != 31)
                f->x[acc.rt] = acc.size == 8 ? ~0ULL : el2_mmio_extend(v, acc.size, acc.sign_extend, acc.wide);
        }
        spin_unlock(&g_lock);
        f->elr = el2_resume_elr(f->esr, f->elr);
        return EL2_VGIC_EMULATED;
    }
    if (g_state != WLAN_BOOT_ST_UP || !(read32(g_port + 0x208) & 1)) {
        /* no module: an empty bus */
        v = acc.size >= 4 ? ~0u : (1u << (8 * acc.size)) - 1;
        if (!acc.write && acc.rt != 31)
            f->x[acc.rt] = acc.size == 8 ? ~0ULL : v;
    } else if (acc.write) {
        val = acc.rt == 31 ? 0 : f->x[acc.rt];
        stage_watch("before a guest write");
        wlan_vcfg_write(&g_vcfg, &g_ops, ipa - WLAN_BOOT_ECAM_IPA, acc.size, (u32)val);
        if (((ipa - WLAN_BOOT_ECAM_IPA) & ~3ull) == 0x04 && g_cmd_logged < CMD_LOG_MAX) {
            u32 o = (u32)(ipa - WLAN_BOOT_ECAM_IPA), w = acc.size >= 4 ? (u32)val : (u32)val & ((1u << (8 * acc.size)) - 1);

            g_cmd_logged++;
            /* off 0x04/0x05 is the command half (forwarded, bits 1, 2, 6, 8, 10), 0x06/0x07 the status half: the guest clearing RW1C bits, never forwarded */
            say("wlan-boot: guest command write off 0x%02x val 0x%x size %u (%s) at +%lu ms: real 0x%08x, exec_stage %u\n", o, w, acc.size,
                (o & 3) < 2 ? "command half" : "status half, not forwarded", ticks_to_msecs(get_ticks() - g_t_up), cfg_rd(NULL, 0x04), bt_stage());
        }
        if (g_log)
            g_log->cmd_now = cfg_rd(NULL, 0x04); /* what the guest left in the real command/status word */
    } else {
        stage_watch("at a guest read");
        v = wlan_vcfg_read(&g_vcfg, &g_ops, ipa - WLAN_BOOT_ECAM_IPA, acc.size);
        if (acc.rt != 31)
            f->x[acc.rt] = acc.size == 8 ? ~0ULL : el2_mmio_extend(v, acc.size, acc.sign_extend, acc.wide);
    }
    if (g_log) {
        g_log->vcfg_reads = g_vcfg.cnt.reads;
        g_log->vcfg_writes = g_vcfg.cnt.writes;
        g_log->vcfg_absent = g_vcfg.cnt.absent;
        g_log->vcfg_bar_writes = g_vcfg.cnt.bar_writes;
        g_log->vcfg_cmd_writes = g_vcfg.cnt.cmd_writes;
        g_log->vcfg_msi_writes = g_vcfg.cnt.msi_writes;
        g_log->bar_home = wlan_vcfg_bar_home(&g_vcfg);
        g_log->vcfg_held = g_vcfg.cnt.held;
        g_log->stage_now = g_stage_seen;
        dc_civac_range(g_log, sizeof(*g_log) + g_log->len + 1);
    }
    spin_unlock(&g_lock);
    f->elr = el2_resume_elr(f->esr, f->elr);
    return EL2_VGIC_EMULATED;
}

bool wlan_boot_bdaddr(u8 out[6])
{
    int ch = adt_path_offset(adt, "/chosen");
    u32 l = 0;
    const void *p = ch < 0 ? NULL : adt_getprop(adt, ch, "mac-address-bluetooth0", &l);

    if (!p || l < 6)
        return false;
    memcpy(out, p, 6);
    return true;
}
#else
typedef int wlan_boot_not_built;
#endif
