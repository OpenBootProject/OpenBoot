/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dbg/dbg_native.h"
#include "dbg/dbg_core.h"
#include "dbg/dbg_guard.h"
#include "dbg/dbg_hw.h"
#include "dbg/dbg_region.h"
#include "dbg/dbg_rsmdart.h"
#include "dbg/dbg_util.h"

#define TBL_PA (DBG_REGION_BASE + DBG_RSMDART_OFF)
#define SID    0u

/* Shim reason: the native TADFU device's DMA goes through dart-rsm (an IOVA Base) and Windows has no model for it. Exit path: withdraw, which every handover and launch runs. */
static struct {
    struct native_kis n;
    struct dbg_rsmdart_saved saved;
    struct native_map map;
    const char *err; /* why native_map_plan refused the last publish, NULL otherwise */
    int rc;
    enum native_why why;
    bool ready_sent;
} nat;

static int dart_rd(void *ctx, u32 off, u32 *val)
{
    u64 v;

    (void)ctx;
    if (dbg_mmio_read(RSMDART_BASE + off, 4, &v))
        return 1;
    *val = (u32)v;
    return 0;
}

static int dart_wr(void *ctx, u32 off, u32 val)
{
    (void)ctx;
    return dbg_mmio_write(RSMDART_BASE + off, 4, val);
}

static int hdr_wr(void *ctx, u32 off, u32 val)
{
    (void)ctx;
    return dbg_mmio_write(RSMDART_HDR_BASE + off, 4, val);
}

static u32 hdr_rd(u32 off)
{
    u64 v;

    return dbg_mmio_read(RSMDART_HDR_BASE + off, 4, &v) ? 0xffffffffu : (u32)v;
}

/* The fields the main core reads, the counters last: it takes the counters first and then the rest. */
static void mirror(volatile struct dbg_mbox *mb)
{
    mb->native_phys = nat.map.phys;
    mb->native_len = nat.map.len;
    mb->native_rc = nat.rc;
    mb->native_why = nat.why;
    mb->native_latched = nat.n.latched;
    mb->native_state = nat.n.st;
#if !DBG_GADGET
    __atomic_store_n(&mb->host_attached, native_host_attached(&nat.n, nat.why) ? 1u : 0u, __ATOMIC_RELEASE); /* native-only: no gadget session_reset sets it (dbg_core.c) */
#endif
    dbg_dmb();
    mb->native_fails = nat.n.fails;
    mb->native_publishes = nat.n.publishes;
}

/* The mapping and the listing. The window was written by this core's verification scan: its lines leave the cache before the device's DMA lands behind them. */
static int map_and_publish(const volatile struct dbg_mbox *mb)
{
    struct native_map m;
    int rc;

    nat.err = native_map_plan(mb->sl_base, mb->sl_size, &m);
    if (nat.err)
        return RSMDART_E_ARG;
    rc = dbg_rsmdart_build((void *)TBL_PA, TBL_PA, m.iova, m.phys, m.len);
    if (rc)
        return rc;
    dbg_dc_civac((const void *)TBL_PA, DBG_RSMDART_TBL_SIZE);
    dbg_dc_civac((const void *)m.phys, m.len);
    dbg_dsb();
    rc = dbg_rsmdart_program(dart_rd, dart_wr, NULL, &nat.saved, SID, dbg_rsmdart_tcr_translate(), dbg_rsmdart_ttbr(TBL_PA), true);
    if (rc)
        return rc;
    rc = dbg_rsmdart_publish(hdr_wr, NULL, m.iova, (u32)m.len, NATIVE_TADFU_XFER);
    if (!rc)
        nat.map = m;
    return rc;
}

/* TCR/TTBR back as iBoot left them is the guarantee (the device has no table); the header clear is on top of it. */
static void unmap(void)
{
    if (nat.saved.valid) {
        int rc = dbg_rsmdart_restore(dart_rd, dart_wr, NULL, &nat.saved);

        if (rc) {
            nat.rc = rc; /* shown by `native` (rc=) and the main core's console line */
            dbg_trace("native: TCR/TTBR restore FAILED rc=%d (%s)", rc, native_rc_name(rc));
        }
    }
    hdr_wr(NULL, RSMDART_HDR_MAGIC, 0);
    hdr_wr(NULL, RSMDART_HDR_DOORBELL, RSMDART_HDR_RING);
}

static void publish(const volatile struct dbg_mbox *mb)
{
    nat.rc = map_and_publish(mb);
    if (nat.rc) {
        unmap();
        native_step(&nat.n, NEV_PUBLISH_FAIL);
        dbg_trace("native: publish FAILED rc=%d (%s)", nat.rc, nat.err ? nat.err : native_rc_name(nat.rc));
        return;
    }
    native_step(&nat.n, NEV_PUBLISH_OK);
    dbg_trace("native: tadfu published iova=0x%lx phys=0x%lx len=0x%lx ttbr=0x%08x", nat.map.iova, nat.map.phys, nat.map.len, dbg_rsmdart_ttbr(TBL_PA));
}

static void step(const volatile struct dbg_mbox *mb, enum native_ev ev)
{
    if (native_step(&nat.n, ev) == NACT_PUBLISH)
        publish(mb);
}

void native_withdraw(enum native_why why)
{
    if (native_step(&nat.n, NEV_HANDOVER) == NACT_WITHDRAW) {
        unmap();
        nat.why = why;
        dbg_trace("native: tadfu withdrawn (%s)", native_why_name(why));
    }
    mirror(dbg_mbox());
}

bool native_latched(void)
{
    return nat.n.latched;
}

void native_rearm_after_abort(void)
{
    if (native_rearm(&nat.n) == NACT_PUBLISH)
        publish(dbg_mbox());
    mirror(dbg_mbox());
}

void native_pass(volatile struct dbg_mbox *mb, u64 now)
{
    u32 req = __atomic_load_n(&mb->native_launch_req, __ATOMIC_ACQUIRE);

    (void)now;
    if (!nat.ready_sent && mb->sl_ready && mb->sl_vstate != DBG_SLV_ASK) {
        nat.ready_sent = true;
        step(mb, NEV_READY);
    }
    if (mb->native_ev) {
        u32 ev = __atomic_exchange_n(&mb->native_ev, 0, __ATOMIC_ACQUIRE); /* the pending mask, taken whole */

        if (native_events(&nat.n, ev & NATIVE_POSTED_MASK) == NACT_PUBLISH)
            publish(mb);
    }
    if (req != mb->native_launch_ack) {
        native_withdraw(NWHY_LAUNCH); /* mirrors before the answer */
        __atomic_store_n(&mb->native_launch_ack, req, __ATOMIC_RELEASE);
    }
    mirror(mb);
}

int native_publish_now(void)
{
    volatile struct dbg_mbox *mb = dbg_mbox();

    if (mb->sl_vstate == DBG_SLV_ASK)
        return RSMDART_E_ARG;
    if (mb->main_stage >= DBG_STAGE_LAUNCHING)
        return NATIVE_E_LAUNCHING; /* the launch withdrew the map; the guest runs or is about to */
    nat.n.st = NATIVE_WANTED; /* by hand, also after a withdraw */
    publish(mb);
    mirror(mb);
    return nat.rc;
}

void native_status(struct native_status *s)
{
    u32 tcr, ttbr;

    s->st = nat.n.st;
    s->latched = nat.n.latched;
    s->publishes = nat.n.publishes;
    s->fails = nat.n.fails;
    s->rc = nat.rc;
    s->phys = nat.map.phys;
    s->len = nat.map.len;
    s->hdr400 = hdr_rd(RSMDART_HDR_MAGIC);
    s->hdr800 = hdr_rd(RSMDART_HDR_DOORBELL);
    s->tcr = dart_rd(NULL, RSMDART_OFF_TCR + 4 * SID, &tcr) ? 0xffffffffu : tcr;
    s->ttbr = dart_rd(NULL, RSMDART_OFF_TTBR + 4 * SID, &ttbr) ? 0xffffffffu : ttbr;
}
