/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include <string.h>

#include "dbg/dbg_core.h"
#include "dbg/dbg_config.h"
#ifdef MON_DOCKCHANNEL
#include "dbg/dbg_dockch.h"
#endif
#include "dbg/dbg_dwc3.h"
#include "dbg/dbg_fbconv.h"
#include "dbg/dbg_guard.h"
#include "dbg/dbg_hw.h"
#include "dbg/dbg_link.h"
#include "dbg/dbg_console.h"
#include "dbg/dbg_mon.h"
#include "dbg/dbg_oblink.h"
#ifdef NATIVE_KIS
#include "dbg/dbg_native.h"
#endif
#include "dbg/dbg_park.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_rsp.h"
#include "dbg/dbg_util.h"
#include "arm_cpu_regs.h"
#include "tso_h2a.h"
#include "utils.h"
#include "wdt_recipe.h"

#ifndef DBG_HOST
#include "chickens.h"
#endif

/* Read and written by dbg_vectors.S in every build, DBG_INLINE included. */
volatile u32 dbg_guard_armed, dbg_guard_hit;
volatile u64 dbg_guard_esr, dbg_guard_far;

/* dbg_vectors.S builds a struct dbg_crash_rec frame of this size with x[] at offset 32. */
_Static_assert(__builtin_offsetof(struct dbg_crash_rec, x) == 32, "dbg_vectors.S frame");
_Static_assert(sizeof(struct dbg_crash_rec) <= 304, "dbg_vectors.S frame");

_Static_assert(DBG_CRASH_OFF + sizeof(struct dbg_crash_rec) <= DBG_TRACE_HDR_OFF, "crash record");

/* The runtime's variables other than the guard's, at DBG_VARS_OFF. */
struct core_vars {
    u64 blink_next, wd_next, wdt_next;
    u32 wdt_redisarm;
    bool blink_on, serror_seen, usb_up;
    struct fbconv fbc;
    bool fbc_on, fbc_refused; /* fbc is set up; the refusal is traced */
    struct dbg_stall stall;
    struct dbg_dwc3 usb;
    struct dbg_link link;
    struct dbg_console con;
    struct dbg_mon mon;
    struct dbg_rsp rsp;
    struct dbg_oblink ob; /* OBLINK=1: the plain-USB link replaces KIS on the gadget (dbg_oblink.h) */
#ifdef MON_DOCKCHANNEL
    /* The monitor on the dockchannel FIFO (dbg_dockch.h): its own stub, sharing the monitor with the one above. dock_base 0: off. */
    struct dbg_rsp rsp_dock;
    struct dockch dock;
    struct dockch_io dock_io;
    struct dockch_con dock_con; /* the lifeline ring on the FIFO while the guest runs, in an image without the gadget */
    u64 dock_base;
#endif
    /* What the stub did not take from ch1 yet; the tail waits here for the next pass. */
    u8 rsp_in[512];
    u32 rsp_in_off, rsp_in_len;
    /* The handover of the machine to a new image (mailbox sl_handover): HO_* and when the drain began */
    u32 ho_state;
    u64 ho_since;
    /* `[dbg] usb: recovered from <cause> (#n)` lines made (usb_notice_pass) and not yet on channel 0: they wait for a session whose host has the console open */
    char notice[2][64];
    u32 notice_n;
    /* What the DWC3 driver saw happen to the link, for the main core's screen (dbg_usb_evlog.h, usb_ev.c): the driver writes, the main loop reads. It lives here, not
     * in struct dbg_dwc3, because dwc3_init clears that one and a restart of the runtime must not lose the story. */
    struct dwc3_evlog evlog;
};

_Static_assert(DBG_VARS_OFF + sizeof(struct core_vars) <= DBG_DMA_OFF, "crash page");
_Static_assert(DBG_LINK_BUF_SIZE == DWC3_IN_MAX_LEN, "kis buffers");
_Static_assert(DBG_LINK_END <= DBG_RSP_OFF, "kis rings");
_Static_assert(DBG_RSP_TX_OFF + DBG_RSP_TX_SIZE <= DBG_TRACE_OFF, "rsp buffers");
_Static_assert(DBG_LINK_END <= DBG_RSP2_OFF && DBG_RSP2_TX_OFF + DBG_RSP_TX_SIZE == DBG_RSP_OFF, "second rsp buffers");
_Static_assert(DBG_STACK_OFF + DBG_STACK_SIZE <= DBG_FBSHOT_OFF && DBG_FBSHOT_OFF + DBG_FBSHOT_SIZE <= DBG_REGION_SIZE,
               "fbshot buffer");

#ifdef DBG_HOST
static struct dbg_mbox host_mbox;
static struct dbg_crash_rec host_crash;
static struct core_vars host_vars;
static u8 host_dma[DBG_DMA_SIZE] __attribute__((aligned(0x4000)));
static u8 host_kisbuf[DBG_LINK_END - DBG_LINK_OFF] __attribute__((aligned(0x4000)));
static u8 host_rspbuf[DBG_RSP_TX_OFF + DBG_RSP_TX_SIZE - DBG_RSP_OFF];
#ifdef MON_DOCKCHANNEL
static u8 host_rsp2buf[DBG_RSP2_TX_OFF + DBG_RSP_TX_SIZE - DBG_RSP2_OFF];
#endif
static u8 host_shot[DBG_FBSHOT_SIZE];
#define MBOX    (&host_mbox)
#define CRASH   (&host_crash)
#define VARS    (&host_vars)
#define DMA     ((void *)host_dma)
#define KISBUF(off) (host_kisbuf + ((off) - DBG_LINK_OFF))
#define RSPBUF(off) (host_rspbuf + ((off) - DBG_RSP_OFF))
#define RSP2BUF(off) (host_rsp2buf + ((off) - DBG_RSP2_OFF))
#define SHOT     host_shot
#define CFGPAGE (&dbg_cfgpage_default)
#else
#define MBOX    ((volatile struct dbg_mbox *)(DBG_REGION_BASE + DBG_MBOX_OFF))
#define CRASH   ((struct dbg_crash_rec *)(DBG_REGION_BASE + DBG_CRASH_OFF))
#define VARS    ((struct core_vars *)(DBG_REGION_BASE + DBG_VARS_OFF))
#define DMA     ((void *)(DBG_REGION_BASE + DBG_DMA_OFF))
#define KISBUF(off) ((u8 *)(DBG_REGION_BASE + (off)))
#define RSPBUF(off) ((u8 *)(DBG_REGION_BASE + (off)))
#define RSP2BUF(off) ((u8 *)(DBG_REGION_BASE + (off)))
#define SHOT     ((u8 *)(DBG_REGION_BASE + DBG_FBSHOT_OFF))
#define CFGPAGE ((const struct dbg_cfgpage *)(DBG_REGION_BASE + DBG_CFG_OFF))
#endif

volatile struct dbg_mbox *dbg_mbox(void)
{
    return MBOX;
}

struct dbg_dwc3 *dbg_usb(void)
{
    return &VARS->usb;
}

struct dwc3_evlog *dbg_usb_evlog(void)
{
    return &VARS->evlog;
}

void *dbg_dma_window(void)
{
    return DMA;
}

struct dbg_link *dbg_link_state(void)
{
    return &VARS->link;
}

u32 dbg_crash_record(const struct dbg_crash_rec *f, u64 now)
{
    u32 count = CRASH->count + 1;
    u32 ms = 100;

    *CRASH = *f;
    CRASH->t = now;
    CRASH->count = count;
    for (u32 i = 1; i < count && ms < 10000; i++)
        ms *= 2;
    return ms < 10000 ? ms : 10000;
}

/* M1.0 runtime (temporary): the heartbeat and a 16x16 block at the FB's top-right corner that
 * toggles every 500 ms. The 16x16 white block both M2 soaks showed in the WinPE picture is this blink (inferred
 * from its size, corner and value, not yet seen to vanish).
 * It runs only while the converter does not (dbg_poll_once): fbconv owns the whole scanout. */
static void blink(volatile struct dbg_cfg *c, u32 px)
{
    /* dbg_republish_fb zeroes fb_base while it changes the geometry: one consistent snapshot, or
     * no blink this time */
    u64 base = c->fb_base;
    dbg_dmb();
    u64 stride = c->fb_stride, width = c->fb_width;
    dbg_dmb();
    if (!base || c->fb_base != base)
        return;
    for (u64 y = 0; y < 16; y++)
        for (u64 x = width - 16; x < width; x++)
            dbg_wr32(base + y * stride + x * 4, px);
}

/* Starts the converter on a consistent snapshot of the geometry, as blink takes one. False while fb_base is 0
 * (dbg_republish_fb is changing the geometry: retried every pass, not latched) or the geometry is refused: the
 * scanout is not 30 bpp, a scanout row is shorter than the shadow's, or the shadow is not whole 64-byte lines.
 * fbconv cleans its source with dc_civac_range, which walks 64-byte lines from the start address, so an unaligned
 * shadow or a width that is not a multiple of 16 pixels would leave the tail of a slice stale. The refusal is
 * traced once. */
static bool fbconv_try_start(struct fbconv *f, volatile struct dbg_cfg *c, u64 shadow)
{
    u64 base = c->fb_base;
    dbg_dmb();
    u64 stride = c->fb_stride, width = c->fb_width, height = c->fb_height, depth = c->fb_depth;
    dbg_dmb();
    if (!base || c->fb_base != base)
        return false;
    if ((depth & 0xff) != 30 || stride < width * 4 || !width || !height || width % 16 || shadow % 64) {
        if (!VARS->fbc_refused)
            dbg_trace("fbconv: geometry refused (depth 0x%lx stride %lu width %lu height %lu shadow 0x%lx)", depth,
                      stride, width, height, shadow);
        VARS->fbc_refused = true;
        return false;
    }
    fbconv_start(f, shadow, width * 4, base, stride, width, height);
    return true;
}

/* One slice of the GOP shadow into the scanout each poll pass, once the main core has published it. The geometry
 * is taken on the first pass and kept: fb_shadow is published at the launch, after dbg_republish_fb (display
 * init) has settled fb_base. */
static void fbconv_pass(volatile struct dbg_mbox *mb, u64 now)
{
    u64 shadow = mb->fb_shadow, ticks, per_ms, t0;
    u32 ms, us;
    bool done;

    if (!shadow)
        return;
    if (!VARS->fbc_on)
        VARS->fbc_on = fbconv_try_start(&VARS->fbc, &mb->cfg, shadow);
    if (!VARS->fbc_on)
        return;
    per_ms = dbg_ticks_per_ms();
    t0 = dbg_now();
    done = fbconv_step(&VARS->fbc, now, FBCONV_SLICE_ROWS, FBCONV_PERIOD_MS * per_ms, &ticks);
    us = (dbg_now() - t0) * 1000 / per_ms;
    if (us > mb->fbconv_slice_max_us)
        mb->fbconv_slice_max_us = us;
    if (!done)
        return;
    ms = ticks / per_ms;
    mb->fbconv_frames++;
    mb->fbconv_last_ms = ms;
    if (ms > mb->fbconv_max_ms)
        mb->fbconv_max_ms = ms;
}

bool dbg_stall_check(struct dbg_stall *s, u64 now, u64 main_hb, u32 stage, bool el2_resident, u64 thresh_ticks)
{
    u64 age = now - s->hb_changed_at;
    bool watched = stage == DBG_STAGE_MAINLOOP || (stage == DBG_STAGE_IN_UEFI && el2_resident);

    if (main_hb != s->last_hb) {
        s->last_hb = main_hb;
        s->hb_changed_at = now;
        if (s->stalled) {
            s->stalled = false;
            dbg_trace("main core resumed");
        }
    } else if (!s->stalled && watched && age >= thresh_ticks) {
        s->stalled = true;
        dbg_trace("main core stalled (stage %s, hb age %u ms)", dbg_stage_name(stage),
                  (u32)(age / dbg_ticks_per_ms()));
    }
    return s->stalled;
}

/*
 * Watchdog item 6 (DC-17): wdt_disable() disarmed the SoC WDT at boot; if something armed it again,
 * disarm it again and say so. K15: what a still-armed WDT does is open, so this keeps it off. The
 * debug core has no AIC access, the IRQ stays masked from the main core's disarm.
 */
static void wdt_check(u64 now)
{
    const volatile struct dbg_cfg *c = &MBOX->cfg;
    struct wdt_banks b = {c->wdt_bank0, c->wdt_bank2, c->wdt_bank3};

    if (now < VARS->wdt_next)
        return;
    VARS->wdt_next = now + CFGPAGE->tun.wdt_check_ms * dbg_ticks_per_ms();
    if (c->wdt_version != 3 || !b.bank0 || !wdt_v3_armed(&b, dbg_rd32))
        return;
    wdt_v3_disarm_ap(&b, dbg_rd32, dbg_wr32);
    wdt_v3_disarm_ctrl(&b, dbg_wr32);
    dbg_wr32(b.bank0 + WDT_B0_GO, 0); /* K30: what wdt_disable writes too */
    dbg_trace("wdt armed, re-disarmed (#%u)", ++VARS->wdt_redisarm);
}

#if DBG_GADGET
/* The link's recoveries (dwc3_recover) as console lines: one `[dbg] usb: recovered from <cause> (#n)` per recovery, queued as dwc3_recovery_take hands it out
 * (two at most wait; a third pushes the oldest out) and written to channel 0 once a session is up whose host has touched the channel, after the console's
 * replay of the log (session_reset restarts it with each configuration), so the line is the last thing the host reads. The trace has them all, at the moment. */


/* ch1 into the stub and its output back to ch1 [PCB-7]. rsp_feed may take less than it is given (a
 * whole packet waits for the reply buffer to drain): the tail stays in rsp_in for the next pass.
 * rsp_tick runs on every pass, session or not: a delayed `reboot` or `usb reset` fires from there. */

#endif

/* The handover of the machine to a new image (`sideload image`; the main core drives it through the mailbox's sl_handover, docs/debug-channel.md).
 * QUIESCE: keep serving until nothing is owed to the host (the reply of the command that asked, the console, the pushes) or HO_DRAIN_MS have
 * passed, then halt the USB controller (dwc3_halt) and answer DBG_STATE_HALTED. GO: the main core has written the park routine into this core's slot
 * of the DBG region (dbg_park.h), and this core jumps there: MMU off, exceptions masked, waiting for good; it is never started again (a stopped core does
 * not restart: the new image takes another one). ABORT: the handover is off, the runtime starts over (a new USB link). */
enum { HO_RUN, HO_DRAIN, HO_HALTED };
#define HO_DRAIN_MS 500

#ifdef MON_DOCKCHANNEL
/* The reply of a command that came over the FIFO has gone out (the host that asked for the handover reads it there). */
static bool dock_drained(void)
{
    return !VARS->dock_base || dockch_idle(&VARS->dock, &VARS->rsp_dock);
}
#else
static bool dock_drained(void)
{
    return true;
}
#endif

static bool handover_drained(void)
{
#if DBG_GADGET
    const struct dbg_link *k = &VARS->link;

    if (!VARS->usb_up)
        return dock_drained();
    (void)k;
    return dock_drained() && !VARS->mon.mb.outstanding && !VARS->mon.owner && !oblink_tx_peek(&VARS->ob.ol, &(const u8 *){0}) && dbg_console_caught_up(&VARS->con) &&
           dwc3_in_pending(&VARS->usb) == 0;
#else
    return dock_drained();
#endif
}

static void handover_pass(volatile struct dbg_mbox *mb, u64 now)
{
    u32 ho = mb->sl_handover;

    if (VARS->ho_state == HO_RUN) {
        if (ho != DBG_HO_QUIESCE)
            return;
        VARS->ho_state = HO_DRAIN;
        VARS->ho_since = now;
        dbg_trace("handover: draining");
        return;
    }
    if (ho == DBG_HO_ABORT || ho == DBG_HO_NONE) { /* HO_DRAIN: nothing was halted yet; the request taken back (even before this pass saw ABORT) is an abort */
        VARS->ho_state = HO_RUN;
        dbg_trace("handover: aborted while draining");
        return;
    }
    if (!handover_drained() && now - VARS->ho_since < (u64)HO_DRAIN_MS * dbg_ticks_per_ms())
        return;
#ifdef NATIVE_KIS
    native_withdraw(NWHY_HANDOVER); /* before the park: the device's DMA must not reach the window once the next image lands in it */
#endif
#if DBG_GADGET
    if (VARS->usb_up) {
        dwc3_halt(&VARS->usb);
        VARS->usb_up = false;
    }
#endif
#ifdef MON_DOCKCHANNEL
    if (VARS->dock_base)
        dockch_release(&VARS->dock); /* the console may write the FIFO again */
#endif
    VARS->ho_state = HO_HALTED;
    /* publish the session's recorded SError BEFORE the HALTED state: the give reads it (mailbox serror_seen) and refuses before the park, so a pending SError is not taken by the
     * restarted core when exception_initialize unmasks A */
    mb->serror_seen = VARS->serror_seen;
    dbg_dmb();
    mb->dbg_state = DBG_STATE_HALTED; /* the main core stages the park slot and says GO on seeing this */
    dbg_dmb();
}

static void runtime_init(u64 now, u32 why);

#ifdef MON_DOCKCHANNEL
/* The FIFO's registers, base = the node's reg[0] (dbg_dockch.h has the offsets and their evidence). */
static u32 dock_tx_free(void *ctx)
{
    return dbg_rd32(*(u64 *)ctx + DOCKCH_TX_FREE_OFF) & DOCKCH_TX_FREE_MASK;
}

static void dock_tx(void *ctx, u8 b)
{
    dbg_wr32(*(u64 *)ctx + DOCKCH_TX_OFF, b);
}

static u32 dock_rx_count(void *ctx)
{
    u32 n = dbg_rd32(*(u64 *)ctx + DOCKCH_RX_CNT_OFF) & DOCKCH_RX_CNT_MASK;

    /* AppleDockChannel's count; XNU's receive_ready register when that one says nothing (which of them counts the UART's RX bytes is not settled: dbg_dockch.h) */
    return n ? n : dbg_rd32(*(u64 *)ctx + DOCKCH_RX_STAT_OFF) & DOCKCH_RX_STAT_MASK;
}

static u32 dock_rx(void *ctx)
{
    return dbg_rd32(*(u64 *)ctx + DOCKCH_RX_OFF);
}

/* The monitor transport on the FIFO, when the main core named one (mailbox dockch_base). Its replies are short O packets, so a reply does not hold the console off for long. */
static void dock_init(const struct dbg_rsp_env *renv)
{
    struct dbg_rsp_env e = *renv;
    struct dockch_io *io = &VARS->dock_io;

    VARS->dock_base = MBOX->dockch_base;
    if (!VARS->dock_base)
        return;
    *io = (struct dockch_io){dock_tx_free, dock_tx, dock_rx_count, dock_rx, &VARS->dock_base};
    if (!e.o_pkt_max || e.o_pkt_max > DOCKCH_O_PKT)
        e.o_pkt_max = DOCKCH_O_PKT;
    rsp_init(&VARS->rsp_dock, RSP2BUF(DBG_RSP2_OFF), DBG_RSP_RX_SIZE, RSP2BUF(DBG_RSP2_TX_OFF), DBG_RSP_TX_SIZE, &e);
    dockch_init(&VARS->dock, io, &MBOX->dockch_lock, &MBOX->dockch);
    dockch_con_init(&VARS->dock_con, renv->ring);
    dbg_trace("dockchannel monitor on, base 0x%lx", VARS->dock_base);
}
#endif

#ifndef DBG_HOST
/* The guard words dbg_vectors.S reads and writes with the MMU off during the probe: to memory before, and any clean line a speculative load brought back dropped after. */
static void park_probe_guard_sync(void)
{
    dbg_dsb();
    dbg_dc_civac((const void *)&dbg_guard_armed, sizeof dbg_guard_armed);
    dbg_dc_civac((const void *)&dbg_guard_hit, sizeof dbg_guard_hit);
    dbg_dc_civac((const void *)&dbg_guard_esr, sizeof dbg_guard_esr);
    dbg_dc_civac((const void *)&dbg_guard_far, sizeof dbg_guard_far);
    dbg_dsb();
}
#else
static void park_probe_guard_sync(void)
{
}
#endif

/* DBG_HO_PROBE: can this core execute its park slot with the MMU off? On a raw install it can (every sideload before 2026-11-15); on a kernel-collection install
 * (kmutil configure-boot without --raw, LocalPolicy arex) hardware runs kc-plain2 and tso-actlr-try saw the core jump there and never write the magic. The answer
 * goes to the main core while it can still abort: the core is in its runtime, halted, with its MMU back on. */
static void park_probe_pass(volatile struct dbg_mbox *mb)
{
    u64 slot = dbg_park_slot((int)mb->cfg.dbg_cpu), ret = 0;
    bool hit;

    if (!slot)
        return;
    dbg_guard_esr = 0;
    dbg_guard_far = 0;
    dbg_guard_hit = 0;
    dbg_guard_armed = 1;
    park_probe_guard_sync();
    /* the pair the go will fetch next to: the pad's, in the image text, or the one the main core copied into the slot */
    ret = dbg_park_probe(mb->park_pad ? (u64)(uintptr_t)dbg_park_pad_probe : slot + DBG_PARK_PROBE_OFF);
    park_probe_guard_sync();
    dbg_guard_armed = 0;
    hit = dbg_guard_hit != 0;
    mb->park_probe_esr = hit ? dbg_guard_esr : 0;
    mb->park_probe_far = hit ? dbg_guard_far : 0;
    dbg_dmb();
    mb->park_probe = !hit && ret == DBG_PARK_PROBE_RET ? DBG_PROBE_RAN : DBG_PROBE_FAULT;
    dbg_dmb();
    dbg_trace("handover: park probe %s (ret 0x%lx esr 0x%lx far 0x%lx)", mb->park_probe == DBG_PROBE_RAN ? "ran" : "faulted", ret, (u64)mb->park_probe_esr,
              (u64)mb->park_probe_far);
}

/* HO_HALTED: nothing else runs, no USB, no blink, no converter. */
static void halted_pass(volatile struct dbg_mbox *mb, u64 now)
{
    u32 ho = mb->sl_handover;

    if (ho == DBG_HO_GO) {
        u64 slot = dbg_park_slot((int)mb->cfg.dbg_cpu); /* 0 for a core without one: the main core never asks then */

        dbg_dsb();
        if (slot)
            dbg_park(slot, mb->park_pad ? 1 : 0);
    } else if (ho == DBG_HO_PROBE) {
        if (mb->park_probe == DBG_PROBE_NONE)
            park_probe_pass(mb);
    } else if (ho == DBG_HO_ABORT) {
        VARS->ho_state = HO_RUN;
#ifdef NATIVE_KIS
        native_rearm_after_abort(); /* the withdraw before the park is undone: the window is served again (runtime_init below starts no gadget on a latched port) */
#endif
        runtime_init(now, DWC3_TRIG_HANDOVER_ABORT); /* a new USB link: the host enumerates again; dbg_state is RUNNING again */
    }
}

/* The monitor and its transports: the RSP stub on KIS channel 1 (the gadget) and, when the main core named the FIFO, the one on the dockchannel. */
static void monitor_init(const volatile lifeline_log_t *ring)
{
    struct dbg_mon_env menv = {
        .mbox = MBOX,
        .usb = &VARS->usb,
        .link = &VARS->link,
        .con = &VARS->con,
        .stall = &VARS->stall,
        .ring = ring,
        .crashes = &CRASH->count,
        .wdt_redisarm = &VARS->wdt_redisarm,
        .mbox_timeout_ms = CFGPAGE->tun.mbox_timeout_ms,
        .shot = SHOT,
        .shot_addr = DBG_REGION_BASE + DBG_FBSHOT_OFF,
        .shot_size = DBG_FBSHOT_SIZE,
#ifdef DBG_INLINE
        .inline_mode = true,
#endif
    };
    struct dbg_rsp_env renv = {
        .mbox = MBOX,
        .cfg = (const struct dbg_cfg *)&MBOX->cfg,
        .ring = ring,
        .mon = &VARS->mon,
        .o_pkt_max = CFGPAGE->tun.o_pkt_max,
    };

    mon_init(&VARS->mon, &menv);
    if (VARS->usb_up) { /* the engine sits on the gadget; its buffers are the KIS ones this image does not use */
        dbg_oblink_init(&VARS->ob, &VARS->mon, &VARS->link, &VARS->con, &VARS->usb, MBOX, (const char *)MBOX->cfg.build_id, KISBUF(DBG_LINK_DEFER_OFF),
                        KISBUF(DBG_CHAN_TX_OFF(1)), DBG_CHAN_RING_SIZE, (char *)RSPBUF(DBG_RSP_TX_OFF), 0x20000);
        dwc3_set_rx(&VARS->usb, dbg_oblink_rx, &VARS->ob);
        dwc3_set_config_hook(&VARS->usb, dbg_oblink_session, &VARS->ob);
        dbg_trace("oblink: CDC gadget, framing v%u", OBL_VER);
    }
    rsp_init(&VARS->rsp, RSPBUF(DBG_RSP_OFF), DBG_RSP_RX_SIZE, RSPBUF(DBG_RSP_TX_OFF), DBG_RSP_TX_SIZE, &renv);
    VARS->rsp_in_off = VARS->rsp_in_len = 0;
#ifdef MON_DOCKCHANNEL
    dock_init(&renv);
#endif
}

/* why: the DWC3_TRIG_* of the init, for the event log */
static void runtime_init(u64 now, u32 why)
{
    const volatile struct dbg_cfg *c = &MBOX->cfg;
    const volatile lifeline_log_t *ring = (const volatile lifeline_log_t *)c->lifeline_base;
#if DBG_GADGET
    struct dbg_dwc3_cfg dc = {
        .regs = c->drd_base,
        .iova_base = c->iova_base,
        .dma = DMA,
        .dma_size = DBG_DMA_SIZE,
        .tun = &CFGPAGE->tun,
        .dark = c->dark,
        .dart_base = c->dart_base,
        .evlog = &VARS->evlog,
        .why = (u8)why,
    };
    bool gadget = true;
    int ret = 0;
#else
    bool gadget = false; /* DBG_GADGET=0: the port is only ever native, nothing of the dwc3 gadget is in this image */

    (void)why;
#endif

#if DBG_GADGET && defined(NATIVE_KIS)
    gadget = !c->native_only && !native_latched(); /* (also a port that went native in this run: an aborted handover must not re-run dwc3_init on it) */
    /* a port the previous image left in native KIS mode: dbg_prepare set up no PHY, DART or dwc3 for it, and none is touched */
#endif
#if DBG_GADGET
    if (gadget)
        ret = dwc3_init(&VARS->usb, &dc, now);
#endif

    VARS->blink_next = VARS->wd_next = VARS->wdt_next = now;
    VARS->blink_on = false;
    VARS->fbc_on = VARS->fbc_refused = false; /* a restarted debug core takes the geometry again */
    VARS->ho_state = HO_RUN;
    VARS->notice_n = 0;
    VARS->wdt_redisarm = 0;
    VARS->stall = (struct dbg_stall){.last_hb = MBOX->main_hb, .hb_changed_at = now};
#if DBG_GADGET
    VARS->usb_up = gadget && !ret;
#else
    VARS->usb_up = false;
#endif
#ifdef MON_DOCKCHANNEL
    VARS->dock_base = 0; /* set again below, with the monitor, when the link came up */
#endif
    if (!gadget) {
        dbg_trace("usb: no gadget, the port is in native KIS mode");
#if DBG_GADGET
    } else if (ret) {
        dbg_trace("usb: dwc3_init failed (%d), no USB", ret);
    } else {
        struct dbg_link_bufs bufs = {0};

        for (u32 i = 0; i < DBG_MAX_CHAN; i++) {
            bufs.chan_rx[i] = KISBUF(DBG_CHAN_RX_OFF(i));
            bufs.chan_tx[i] = KISBUF(DBG_CHAN_TX_OFF(i));
        }
        dbg_link_init(&VARS->link, &bufs);
        /* the only DRAM the portal 0x10 PAWs may write; none, and no doorbell, while the main core's candidate is still to be proved (window_verify_pass answers, and a
         * restart of this runtime in the middle of the proof starts it again) */
        if (MBOX->sl_vstate == DBG_SLV_ASK)
            dbg_sideload_scan_begin(&VARS->link.tadfu, MBOX->sl_base, MBOX->sl_size);
        else
            dbg_sideload_set_window(&VARS->link.tadfu, MBOX->sl_base, MBOX->sl_size);
        VARS->link.tadfu.ready = &MBOX->sl_ready; /* the doorbell stays zeros until the main core says its boot-time bring-up is through */
        dbg_console_init(&VARS->con, ring);
#endif
    }
    if (VARS->usb_up || !gadget) /* a failed gadget leaves no monitor, as it always did */
        monitor_init(ring);
#ifndef DBG_INLINE
    /* RUNNING says the link is up, so a fault on the main core may park it and wait for
     * `monitor reboot` (exc_dbg_can_park); STARTED, with no USB, does not. The monitor on the FIFO is a link too. */
    bool serving = VARS->usb_up;
#ifdef MON_DOCKCHANNEL
    serving = serving || VARS->dock_base;
#endif
    MBOX->dbg_state = serving ? DBG_STATE_RUNNING : DBG_STATE_STARTED;
#endif
}

void dbg_runtime_init(u64 now)
{
    runtime_init(now, DWC3_TRIG_START);
}

/* The sideload window's verification (dbg_sideload.h): the main core's candidate block, every page of it probed by this core, which is the one that writes it. A few
 * pages a pass, so the USB link and the console go on being served; the answer replaces sl_base and sl_size with the longest run that passed. */
static void window_verify_pass(volatile struct dbg_mbox *mb)
{
    struct dbg_sideload *t = &VARS->link.tadfu;

    if (t->scan.state != DBG_SIDELOAD_V_SCANNING) {
        if (mb->sl_vstate != DBG_SLV_ASK)
            return;
        dbg_dmb(); /* the candidate was written before the state */
        dbg_sideload_scan_begin(t, mb->sl_base, mb->sl_size);
    }
    if (!dbg_sideload_scan_step(t, DBG_SLV_PAGES_PER_PASS))
        return;
    mb->sl_base = t->win.base;
    mb->sl_size = t->win.size;
    mb->sl_vpages = t->scan.pages;
    mb->sl_vbad = t->scan.bad_pages;
    mb->sl_vfirst = t->scan.bad_first;
    mb->sl_vesr = t->scan.bad_esr;
    dbg_dmb();
    mb->sl_vstate = DBG_SLV_DONE;
    dbg_trace("sideload window: %u of %u pages probed bad (first 0x%lx, esr 0x%lx), window 0x%lx+0x%lx", t->scan.bad_pages, t->scan.pages, t->scan.bad_first,
              t->scan.bad_esr, t->win.base, t->win.size);
}

/* G-TS: the temperature sweep is not here. It runs on the EL2 service core's tick (cpuperf_gts_host.c), so a DARK boot, which never starts this core, still has a guard input
 * (check_gts_host.sh, debug_core_has_no_gts_producer). `cpuperf gts on|off` only sets the mailbox word the producer reads (cmd_cpuperf in dbg_mon.c). */

#if DBG_GADGET
/* The main core's request for a reconnect after a Type-C re-attach (mailbox usb_rc_*): answered here, the one core that touches the controller. Not while a handover
 * has the link; the request waits. */
static void reconnect_pass(volatile struct dbg_mbox *mb, u64 now)
{
    u32 req = __atomic_load_n(&mb->usb_rc_req, __ATOMIC_ACQUIRE);

    if (req == mb->usb_rc_done || mb->sl_handover != DBG_HO_NONE || VARS->ho_state != HO_RUN)
        return;
    mb->usb_rc_result = (u32)dwc3_reconnect_by(&VARS->usb, now, mb->usb_rc_resets, mb->usb_rc_trig == DBG_RC_TRIG_VDM);
    __atomic_store_n(&mb->usb_rc_done, req, __ATOMIC_RELEASE);
}

/* The vital signs of the OUT and IN endpoints, the KIS transmit side and the TADFU push for the main core's one line a second (usb_diag.c): published with the watchdog, the registers read here. */
static void usb_diag_pass(void)
{
    struct dwc3_diag g;

    dwc3_diag_fill(&VARS->usb, &g);
    g.deferred = VARS->link.st.deferred;
    g.defer_len = VARS->link.defer_len;
    for (u32 c = 0; c < 2; c++) {
        const struct dbg_chan *ch = &VARS->link.chan[c];

        g.ch_tx[c] = dbg_chan_tx_avail(ch);
        g.ch_flags[c] = ch->active | ch->push_on << 1 | (u32)ch->read_since_off << 2;
        g.push_rearms += ch->push_rearms;
    }
    g.con_behind = !dbg_console_caught_up(&VARS->con);
    g.push_busy = !dwc3_push_free(&VARS->usb);
    g.k_deferred = VARS->link.st.deferred;
    g.k_drop_busy = VARS->link.st.drop_busy;
    g.k_send_err = VARS->link.st.send_err;
    g.sq_n = VARS->link.sq_n;
    g.push_writes = VARS->link.push_writes;
    g.push_mask = VARS->link.push_mask;
    g.obl_txq = VARS->ob.ol.txhead - VARS->ob.ol.txtail;
    g.obl_rx = VARS->ob.rx_bytes;
    g.obl_tx = VARS->ob.tx_bytes;
    g.obl_busy = VARS->ob.tx_busy;
    g.obl_txmax = VARS->ob.txq_max;
    g.obl_acks = VARS->ob.ol.n_acks;
    g.obl_fed = (u32)VARS->ob.rx_bytes;
    g.obl_frames = VARS->ob.ol.n_frames;
    g.obl_bad_crc = VARS->ob.ol.n_bad_crc;
    g.obl_partial = VARS->ob.ol.n_partial;
    g.obl_pdata = VARS->ob.ol.n_pdata;
    g.obl_porder = VARS->ob.ol.n_porder;
    dwc3_diag_publish(&VARS->evlog, &g);
}

#endif

void dbg_poll_once(u64 now)
{
    volatile struct dbg_mbox *mb = dbg_mbox();

    if (VARS->ho_state == HO_HALTED) {
        halted_pass(mb, now);
        return;
    }
    if (mb->sl_handover != DBG_HO_NONE || VARS->ho_state != HO_RUN) {
        handover_pass(mb, now);
        if (VARS->ho_state == HO_HALTED)
            return;
    }
#if DBG_GADGET
    if (VARS->usb_up) {
        dwc3_poll(&VARS->usb, now);
        reconnect_pass(mb, now);
        dbg_oblink_pass(&VARS->ob, now);
        if (now >= VARS->wd_next) {
            VARS->wd_next = now + CFGPAGE->tun.wd_period_ms * dbg_ticks_per_ms();
            dwc3_watchdog(&VARS->usb, now);
            usb_diag_pass();
        }
    }
#endif
#ifdef MON_DOCKCHANNEL
    if (VARS->dock_base) { /* also with the gadget down: this transport does not need it */
        dockch_pass(&VARS->dock, &VARS->rsp_dock, now);
        if (!VARS->usb_up) { /* no gadget: dbg_console_tick has no channel 0, so the guest's ring lines (edk2 DEBUG) go out on the FIFO's */
            if (mb->main_stage == DBG_STAGE_IN_UEFI)
                dockch_con_pass(&VARS->dock_con, &VARS->dock);
            else
                dockch_con_follow(&VARS->dock_con); /* what the main core printed before the guest started is on the FIFO already */
        }
        mb->dockch_passes = VARS->dock.passes;
        mb->dockch_rx = VARS->dock.rx_total;
        mb->dockch_tx = VARS->dock.tx_total;
        mb->dockch_busy = VARS->dock.lock_busy;
        mb->dockch_lost = VARS->dock.lock_lost;
        mb->dockch_last = VARS->dock.last_rx;
    }
#endif
    window_verify_pass(mb);
#ifdef NATIVE_KIS
    native_pass(mb, now);
#endif
    wdt_check(now);
    dbg_stall_check(&VARS->stall, now, mb->main_hb, mb->main_stage, mb->el2_status != 0,
                    CFGPAGE->tun.main_stall_ms * dbg_ticks_per_ms());
    fbconv_pass(mb, now);
    if (!VARS->fbc_on && now >= VARS->blink_next) {
        VARS->blink_next = now + 500 * dbg_ticks_per_ms();
        VARS->blink_on = !VARS->blink_on;
        blink(&mb->cfg, VARS->blink_on ? 0xffffffff : 0);
    }
    mb->dbg_hb++;
}

void dbg_run(void)
{
    for (;;)
        dbg_poll_once(dbg_now());
}

#ifndef DBG_HOST

#define STACK_TOP (DBG_REGION_BASE + DBG_STACK_OFF + DBG_STACK_SIZE)
#define ISR_A     (1UL << 8)

extern char dbg_vectors[];
/* dbg_vectors.S: SP = top, then jump to fn. */
void dbg_on_stack(u64 top, void (*fn)(void)) __attribute__((noreturn));
void dbg_crash_restart(const struct dbg_crash_rec *f) __attribute__((noreturn));

u64 dbg_core_mpidr __attribute__((section(".data.smp_shared"))) = 0;
u64 dbg_core_hw_mpidr __attribute__((section(".data.smp_shared"))) = 0;
volatile u32 *dbg_spin_flag;
volatile u64 *dbg_mmu_ready;
/* dbg_vectors.S builds the crash frame below this, whatever SP was at the fault. Set by dbg_core_entry on the debug core itself (MMU off, so the store
 * reaches memory) before VBAR points at the vectors: the DBG region is derived at the start of the boot (ob_layout.h), not a link-time constant. */
u64 dbg_stack_top;

/*
 * Aff1:Aff0 only (K13). The M5 cpu17 (ADT die 0, cluster 2, core 5) reads MPIDR 0x80010205, Aff2 = 1,
 * while smp_cpu_mpidr() gives 0x205 from the ADT; with Aff2 compared the core never found itself.
 */
bool dbg_core_is_me(void)
{
    return dbg_core_mpidr && (mrs(MPIDR_EL1) & 0xffff) == (dbg_core_mpidr & 0xffff);
}

static void __attribute__((noreturn)) dbg_restart(void)
{
    dbg_runtime_init(dbg_now());
    dbg_run();
}

void dbg_crash_restart(const struct dbg_crash_rec *f)
{
    u64 t0 = dbg_now();
    u32 ms = dbg_crash_record(f, t0);

    dbg_mbox()->dbg_state = DBG_STATE_RESTARTING;
    dbg_trace("crash %u: esr 0x%lx elr 0x%lx far 0x%lx, restart in %u ms", CRASH->count, f->esr,
              f->elr, f->far, ms);
    while (dbg_now() - t0 < ms * dbg_ticks_per_ms())
        ;
    dbg_on_stack(STACK_TOP, dbg_restart);
}

static void __attribute__((noreturn)) dbg_core_start(void)
{
    u32 part, rev;
    const char *name;

    init_cpu_noprint(&part, &rev, &name);
    /* The stack fix of mmu_secondary_init, for this stack: it was written with the MMU off. */
    dbg_dsb();
    dbg_dc_civac((void *)(DBG_REGION_BASE + DBG_STACK_OFF), DBG_STACK_SIZE);
    dbg_dsb();
    mmu_secondary_init();

    *dbg_mmu_ready = 1;
    dbg_dmb();
    *dbg_spin_flag = 1;
    dbg_dmb();
    dbg_mbox()->dbg_state = DBG_STATE_STARTED;
    dbg_runtime_init(dbg_now());
    dbg_run();
}

#ifdef TSO_GUEST
/*
 * One guarded MRS on the debug core: the debug vectors (dbg_vectors.S) record a sync fault while
 * dbg_guard_armed is set and skip the faulting instruction (the guarded_load/guarded_store pattern, one
 * instruction per access so ELR + 4 skips exactly it). A read this core cannot take — ACTLR_EL12 with
 * HCR_EL2.E2H=0 is the H2a case — is an "undef" field, never a crash: the own row must not prevent the
 * DBG_CMD_TSOH2A post and the other 17 rows.
 */
static bool dbg_sysreg_read_guarded_own(u64 (*read)(void), u64 *val)
{
    u64 v = 0;

    dbg_guard_hit = 0;
    dbg_guard_armed = 1;
    v = read();
    dbg_guard_armed = 0;
    dbg_dsb();
    if (dbg_guard_hit)
        return false;
    *val = v;
    return true;
}

static u64 h2a_rd_hcr(void)
{
    return mrs(HCR_EL2);
}

static u64 h2a_rd_midr(void)
{
    return mrs(MIDR_EL1);
}

static u64 h2a_rd_mpidr(void)
{
    return mrs(MPIDR_EL1);
}

static u64 h2a_rd_aidr(void)
{
    return mrs(SYS_AIDR_EL1);
}

static u64 h2a_rd_actlr_el2(void)
{
    return mrs(SYS_ACTLR_EL2);
}

static u64 h2a_rd_actlr_el1(void)
{
    return mrs(SYS_ACTLR_EL1);
}

static u64 h2a_rd_actlr_el12(void)
{
    return mrs(SYS_ACTLR_EL12);
}

/*
 * The H2a D0 row of the debug core itself ("monitor tsoh2a").
 *
 * E2H audit (hw-tso-h2a run, ref 76c74c9d): _cpu_reset_c calls dbg_core_entry BEFORE exception_initialize,
 * and dbg_core_entry sets only VBAR_EL2/DAIF/TPIDR_EL2, so this core's HCR_EL2.E2H is 0 — it is NOT set to 1
 * for this diagnostic. Consequences, all reported honestly on the line via the e2h= field (bit 34 of the
 * guarded HCR read, printed by dbg_mon.c): actlr_el2 is the explicit EL2 encoding and is the EL2 bank on
 * every core whatever e2h= says; actlr_el1 is the EL2 bank only where e2h=1 — on this core e2h=0 and it is
 * this core's native EL1-bank read (Apple) or an UNDEF skipped by the guard, NEVER presented as an EL2-bank
 * measurement; actlr_el12 UNDEFs at EL2 with E2H=0 and prints undef. Every field goes through
 * dbg_sysreg_read_guarded_own, so no field can crash the runtime before the post.
 */
void dbg_tsoh2a_own_row(struct tso_h2a_row *row)
{
    static u64 (*const rd[TSO_H2A_NREGS])(void) = {h2a_rd_hcr, h2a_rd_midr, h2a_rd_mpidr, h2a_rd_aidr,
                                                   h2a_rd_actlr_el2, h2a_rd_actlr_el1, h2a_rd_actlr_el12};

    memset(row, 0, sizeof *row);
    for (u32 i = 0; i < TSO_H2A_NREGS; i++) {
        u64 v;

        if (dbg_sysreg_read_guarded_own(rd[i], &v)) {
            row->val[i] = v;
            row->valid |= BIT(i);
        }
    }
    row->state = TSO_H2A_DONE;
}
#endif

void dbg_core_entry(void *stack)
{
    (void)stack;
    dbg_stack_top = STACK_TOP;
    dbg_dsb();
    msr(VBAR_EL2, (u64)dbg_vectors);
    sysop("isb");
    msr(DAIF, 0xf << 6);
    msr(TPIDR_EL2, dbg_mbox()->cfg.dbg_cpu);
    /* What this core reads as MPIDR, for the handoff's debug record (the guest's list must not hold it). The MMU is off: the line
     * goes to PoC where the main core's cached read finds it. */
    dbg_core_hw_mpidr = mrs(MPIDR_EL1) & 0xffffff;
    dbg_dsb();
    dbg_dc_civac(&dbg_core_hw_mpidr, sizeof dbg_core_hw_mpidr);
    dbg_dsb();
    dbg_on_stack(STACK_TOP, dbg_core_start);
}

#endif

#if !defined(DBG_HOST) && !defined(DBG_INLINE)

static void check_serror(void)
{
    if (!VARS->serror_seen && (mrs(ISR_EL1) & ISR_A)) {
        VARS->serror_seen = true;
        dbg_trace("SError pending, machine state uncertain");
    }
}

/* One instruction per access, so the vector's ELR += 4 skips exactly it on a fault. */
static int guarded_load(u64 addr, u32 width, u64 *val)
{
    u64 v = 0;

    dbg_guard_hit = 0;
    dbg_guard_armed = 1;
    switch (width) {
        case 1:
            __asm__ volatile("ldrb %w0, [%1]" : "+r"(v) : "r"(addr) : "memory");
            break;
        case 2:
            __asm__ volatile("ldrh %w0, [%1]" : "+r"(v) : "r"(addr) : "memory");
            break;
        case 4:
            __asm__ volatile("ldr %w0, [%1]" : "+r"(v) : "r"(addr) : "memory");
            break;
        default:
            __asm__ volatile("ldr %0, [%1]" : "+r"(v) : "r"(addr) : "memory");
            break;
    }
    dbg_guard_armed = 0;
    dbg_dsb();
    check_serror();
    *val = v;
    return dbg_guard_hit ? DBG_EFAULT : DBG_OK;
}

static int guarded_store(u64 addr, u32 width, u64 v)
{
    dbg_guard_hit = 0;
    dbg_guard_armed = 1;
    switch (width) {
        case 1:
            __asm__ volatile("strb %w0, [%1]" ::"r"(v), "r"(addr) : "memory");
            break;
        case 2:
            __asm__ volatile("strh %w0, [%1]" ::"r"(v), "r"(addr) : "memory");
            break;
        case 4:
            __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(addr) : "memory");
            break;
        default:
            __asm__ volatile("str %0, [%1]" ::"r"(v), "r"(addr) : "memory");
            break;
    }
    dbg_guard_armed = 0;
    dbg_dsb();
    check_serror();
    return dbg_guard_hit ? DBG_EFAULT : DBG_OK;
}

#include "dbg/dbg_guard_access.h"

bool dbg_serror_pending(void)
{
    return VARS->serror_seen;
}

u64 dbg_guard_last_esr(void)
{
    return dbg_guard_esr;
}

#endif
