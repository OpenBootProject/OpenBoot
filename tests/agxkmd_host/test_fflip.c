// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 12 (084): the full-path flip machine (core/agx_fflip.c) against a fake EL2 flip service (a DCP that commits a swap 0.7 ms after SHOW and latches it at its
 * own 120 Hz vblank; EL2's gate makes seq_done the displayed seq) and a fake dxgkrnl flip queue (MaxQueuedFlipOnVSync 1: the next SetVidPnSourceAddress comes only after
 * the vsync that reported the previous address; DWM then renders into the buffer that left the screen). */
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_fflip.h"
#include "../../win/gpu/agxumd/agx_submit_abi.h"

#define W 3456u
#define H 2234u
#define PITCH 13824u
#define PER 8333u

/* ---- the fake flip service ---- */
struct fel2 {
    uint64_t now, caps;
    uint32_t phase_us;            /* the panel's vblank phase against t = 0 */
    int mapped[8];
    uint64_t pa[8], bytes[8];
    uint8_t panel;                /* the slot the panel scans */
    int busy;                     /* a swap at the DCP, not displayed */
    uint8_t sw_slot;
    uint64_t sw_commit, sw_disp;
    uint32_t seq, done, events;
    int dead, refuse_at;          /* refuse_at: the SHOW of this seq is refused (FAIL: the boot framebuffer back) */
    int gone;
    unsigned n_show, n_busy, n_map, n_unmap, n_unmap_refused, n_map_refused, n_show_bad_slot;
};
static struct fel2 E;

static uint64_t next_vblank(uint64_t t)
{
    uint64_t k = (t + PER - E.phase_us) / PER;
    uint64_t v = k * PER + E.phase_us;

    while (v <= t)
        v += PER;
    return v;
}

static void fel2_advance(void)
{
    if (E.busy && E.now >= E.sw_disp) {
        E.busy = 0;
        E.panel = E.sw_slot;
        E.done = E.seq;
        E.events |= AGX_DFLIP_EV_DONE;
    }
}

static int64_t fel2_call(void *ctx, uint32_t op, const uint64_t a[5], uint64_t r[6])
{
    (void)ctx;
    memset(r, 0, 6 * sizeof r[0]);
    fel2_advance();
    if (E.dead && op != AGX_DFLIP_OP_PROBE)
        return AGX_DFLIP_E_NO_SESSION;
    switch (op) {
    case AGX_DFLIP_OP_PROBE:
        r[0] = E.caps;
        r[1] = 8;
        r[2] = 148;
        r[3] = (uint64_t)W | ((uint64_t)H << 32);
        r[4] = PITCH;
        r[5] = 1u | (120u << 16);
        return 0;
    case AGX_DFLIP_OP_IRQ:
        return 0;
    case AGX_DFLIP_OP_GATE:
        if (!(E.caps & AGX_DFLIP_CAP_LATCH))
            return AGX_DFLIP_E_INVALID;
        E.gone = (a[1] & 2u) && (E.caps & AGX_DFLIP_CAP_GONE);
        r[0] = a[0] | ((uint64_t)E.gone << 33);
        return 0;
    case AGX_DFLIP_OP_MAP: {
        uint64_t s = a[0];

        if (s >= 8 || E.mapped[s] || (a[1] & 0x3fff) || (a[2] & 0x3fff) || a[2] == 0) {
            E.n_map_refused++;
            return AGX_DFLIP_E_DART;
        }
        E.mapped[s] = 1;
        E.pa[s] = a[1];
        E.bytes[s] = a[2];
        E.n_map++;
        r[0] = 0x10020000000ull + s * 0x2000000ull;
        return 0;
    }
    case AGX_DFLIP_OP_UNMAP: {
        uint64_t s = a[0];

        if (s >= 8 || !E.mapped[s])
            return AGX_DFLIP_E_INVALID;
        if (s == E.panel || (E.busy && s == E.sw_slot)) {
            E.n_unmap_refused++;
            return AGX_DFLIP_E_BUSY;
        }
        E.mapped[s] = 0;
        E.n_unmap++;
        return 0;
    }
    case AGX_DFLIP_OP_SHOW: {
        uint8_t s = (uint8_t)a[0];

        if (E.busy) {
            E.n_busy++;
            return AGX_DFLIP_E_BUSY;
        }
        if (s != AGX_DFLIP_SLOT_BOOT && (s >= 8 || !E.mapped[s])) {
            E.n_show_bad_slot++;
            return AGX_DFLIP_E_INVALID;
        }
        E.n_show++;
        E.seq++;
        r[0] = E.seq;
        if ((int)E.seq == E.refuse_at) {
            E.panel = AGX_DFLIP_SLOT_BOOT;
            E.done = E.seq;
            E.events |= AGX_DFLIP_EV_FAIL;
            return 0;
        }
        E.busy = 1;
        E.sw_slot = s;
        E.sw_commit = E.now + 700;
        E.sw_disp = next_vblank(E.sw_commit);
        return 0;
    }
    case AGX_DFLIP_OP_STATUS:
        r[0] = E.seq;
        r[1] = E.done;
        r[2] = E.dead ? AGX_DFLIP_ST_DEAD : (E.busy ? AGX_DFLIP_ST_BUSY : AGX_DFLIP_ST_IDLE);
        r[4] = E.panel;
        r[5] = E.events | (E.dead ? AGX_DFLIP_EV_DEAD : 0);
        E.events &= ~(uint32_t)a[0];
        return 0;
    default:
        return AGX_DFLIP_E_INVALID;
    }
}

static unsigned n_clean_map, n_clean_each;
static void fake_before_show(void *ctx, uint64_t pa, uint64_t bytes, uint32_t why)
{
    (void)ctx;
    (void)pa;
    (void)bytes;
    if (why == 1)
        n_clean_map++;
    else
        n_clean_each++;
}

static void fel2_reset(uint64_t caps, uint32_t phase)
{
    memset(&E, 0, sizeof E);
    E.caps = caps;
    E.phase_us = phase;
    E.panel = AGX_DFLIP_SLOT_BOOT;
    n_clean_map = n_clean_each = 0;
}

static const struct agx_fflip_ops OPS = {NULL, fel2_call, fake_before_show};

#define CAPS_079 0x3f9u /* SHOW IRQ LATCH GATE_SUB TIMES GONE: the 079 image */

/* a linear (or compressed) full-panel primary of segment 1 */
static struct agx_fflip_frame prim(unsigned i, uint32_t layout, uint64_t fence)
{
    struct agx_fflip_frame f;

    memset(&f, 0, sizeof f);
    f.h = (void *)(uintptr_t)(0x1000 + i);
    f.seg = 1;
    f.addr = (int64_t)(0x10000000ll + (int64_t)i * 0x2000000ll);
    f.desc_ok = 1;
    f.desc.layout = layout;
    f.desc.format = AGX_FMT_BGRA8_UNORM;
    f.desc.width = W;
    f.desc.height = H;
    f.desc.pitch_bytes = layout == AGX_LAYOUT_LINEAR ? PITCH : 0;
    f.bytes = 0x1d80000; /* 30.9 MB rounded to 64 KiB */
    f.pa_ok = 1;
    f.pa = 0x10b00000000ull + (uint64_t)i * 0x2000000ull;
    f.fence = fence;
    return f;
}

TEST(fflip_eligible_takes_only_what_the_dcp_scans_as_it_is)
{
    struct agx_fflip_frame f = prim(0, AGX_LAYOUT_LINEAR, 0);
    uint64_t mb;
    const char *why;

    CHECK_EQ(agx_fflip_eligible(&f, W, H, &mb, &why), AGX_OK);
    CHECK_EQ(mb, 1885ull * 0x4000ull);
    f.desc.format = AGX_FMT_BGRX8_UNORM;
    CHECK_EQ(agx_fflip_eligible(&f, W, H, &mb, &why), AGX_OK);
    f = prim(0, AGX_LAYOUT_COMPRESSED, 0);
    CHECK_EQ(agx_fflip_eligible(&f, W, H, &mb, &why), AGX_EINVAL);
    CHECK(strstr(why, "compressed") != NULL);
    f = prim(0, AGX_LAYOUT_LINEAR, 0);
    f.desc.format = AGX_FMT_RGBA8_UNORM;
    CHECK_EQ(agx_fflip_eligible(&f, W, H, &mb, &why), AGX_EINVAL);
    f = prim(0, AGX_LAYOUT_LINEAR, 0);
    f.desc.width = 1920;
    CHECK_EQ(agx_fflip_eligible(&f, W, H, &mb, &why), AGX_EINVAL);
    f = prim(0, AGX_LAYOUT_LINEAR, 0);
    f.desc.pitch_bytes = PITCH + 4;
    CHECK_EQ(agx_fflip_eligible(&f, W, H, &mb, &why), AGX_EINVAL);
    f = prim(0, AGX_LAYOUT_LINEAR, 0);
    f.pa += 0x1000;
    CHECK_EQ(agx_fflip_eligible(&f, W, H, &mb, &why), AGX_EINVAL);
    f = prim(0, AGX_LAYOUT_LINEAR, 0);
    f.pa_ok = 0;
    CHECK_EQ(agx_fflip_eligible(&f, W, H, &mb, &why), AGX_EINVAL);
    f = prim(0, AGX_LAYOUT_LINEAR, 0);
    f.bytes = 0x1000000;
    CHECK_EQ(agx_fflip_eligible(&f, W, H, &mb, &why), AGX_EINVAL);
    f = prim(0, AGX_LAYOUT_LINEAR, 0);
    f.desc_ok = 0;
    CHECK_EQ(agx_fflip_eligible(&f, W, H, &mb, &why), AGX_EINVAL);
}

TEST(fflip_init_probe_and_gate)
{
    struct agx_fflip m;
    const char *why = "";

    fel2_reset(CAPS_079, 3000);
    CHECK_EQ(agx_fflip_init(&m, &OPS, W, H, 0, 1, 1, 0, &why), AGX_OK);
    CHECK(m.live && m.gone && m.el2_latch);
    CHECK_EQ(m.hz, 120);
    CHECK_EQ(m.gate_us, PER);
    CHECK_EQ(m.nslots, 8);
    fel2_reset(CAPS_079, 3000);
    CHECK_EQ(agx_fflip_init(&m, &OPS, W, H, 60, 0, 1, 0, &why), AGX_OK);
    CHECK(!m.gone && m.el2_latch);
    CHECK_EQ(m.hz, 60);
    fel2_reset(0x9u, 3000); /* the 068 image: no latch, the KMD waits one period after done */
    CHECK_EQ(agx_fflip_init(&m, &OPS, W, H, 0, 1, 1, 0, &why), AGX_OK);
    CHECK(!m.el2_latch && !m.gone);
    fel2_reset(CAPS_079, 3000);
    CHECK_EQ(agx_fflip_init(&m, &OPS, 1920, 1080, 0, 1, 1, 0, &why), AGX_EINVAL); /* the panel is not the boot mode */
    fel2_reset(0, 3000); /* caps 0 = no live session */
    CHECK_EQ(agx_fflip_init(&m, &OPS, W, H, 0, 1, 1, 0, &why), AGX_EINVAL);
    CHECK(!m.live);
}

/* The fake dxgkrnl + DWM. Buffers: n primaries round robin. Each tick: run, report; when the report carries the address of the flip dxgkrnl waits for, that flip is done, the
 * buffer shown before it goes back to DWM (checked: not on the panel, not in the swap at the DCP) and the next flip is issued at once (run again: the DPC wake). */
struct fdx {
    struct agx_fflip m;
    unsigned nbuf, next, ticks, flips_done, reports_new, reuse_on_panel, order_bad, copies;
    int64_t waiting, last_rep;
    int waiting_valid;
    int cur_buf, prev_buf;
    uint32_t layout_of[16];
    uint64_t fence_sub, fence_done;
};

static void fdx_flip(struct fdx *x)
{
    struct agx_fflip_frame f = prim(x->next, x->layout_of[x->next], x->fence_sub);
    struct agx_fflip_out o;

    x->waiting = f.addr;
    x->waiting_valid = 1;
    x->next = (x->next + 1) % x->nbuf;
    (void)agx_fflip_frame_in(&x->m, &f, E.now);
    agx_fflip_run(&x->m, E.now, x->fence_done, &o); /* the DPC wake after the latch */
    if (o.copy)
        x->copies++;
}

static void fdx_tick(struct fdx *x)
{
    struct agx_fflip_out o;

    agx_fflip_run(&x->m, E.now, x->fence_done, &o);
    if (o.copy)
        x->copies++;
    x->ticks++;
    if (o.report_valid) {
        if (o.report_addr != x->last_rep) {
            x->reports_new++;
            if (!(x->waiting_valid && o.report_addr == x->waiting))
                x->order_bad++; /* a reported address that dxgkrnl did not flip last */
        }
        x->last_rep = o.report_addr;
    }
    agx_fflip_reported(&x->m, E.now);
    if (x->waiting_valid && o.report_valid && o.report_addr == x->waiting) {
        unsigned b = (unsigned)((x->waiting - 0x10000000ll) / 0x2000000ll);
        x->waiting_valid = 0;
        x->flips_done++;
        x->prev_buf = x->cur_buf;
        x->cur_buf = (int)b;
        /* DWM gets prev_buf back and writes it: it must not be on the panel or at the DCP */
        if (x->prev_buf >= 0 && x->layout_of[x->prev_buf] == AGX_LAYOUT_LINEAR) {
            for (unsigned s = 0; s < 8; s++)
                if (E.mapped[s] && E.pa[s] == prim((unsigned)x->prev_buf, 0, 0).pa && (E.panel == s || (E.busy && E.sw_slot == s)))
                    x->reuse_on_panel++;
        }
        fdx_flip(x);
    }
}

static void fdx_run(struct fdx *x, uint64_t us)
{
    uint64_t end = E.now + us;

    while (E.now < end) {
        /* the vsync grid of the KMD: every 8333 us, plus 1 ms re-polls in between (o.repoll) */
        for (int k = 0; k < 8; k++) {
            struct agx_fflip_out o;

            E.now += PER / 8;
            agx_fflip_run(&x->m, E.now, x->fence_done, &o);
            if (o.copy)
                x->copies++;
        }
        E.now += PER - 8 * (PER / 8);
        fdx_tick(x);
    }
}

static void fdx_start(struct fdx *x, unsigned nbuf, uint64_t caps, uint32_t phase)
{
    const char *why = "";

    memset(x, 0, sizeof *x);
    fel2_reset(caps, phase);
    x->nbuf = nbuf;
    x->cur_buf = x->prev_buf = -1;
    x->last_rep = -1;
    CHECK_EQ(agx_fflip_init(&x->m, &OPS, W, H, 0, 1, 1, 0, &why), AGX_OK);
    fdx_flip(x);
}

TEST(fflip_dwm_three_primaries_one_flip_at_the_display_reported_in_order)
{
    struct fdx x;

    fdx_start(&x, 3, CAPS_079, 3000); /* vblank 3 ms after our tick: a flip posted at a tick is displayed before the next one */
    fdx_run(&x, 2000000);
    CHECK(x.flips_done >= 230); /* 120 Hz: about 240 in 2 s */
    CHECK_EQ(E.n_map, 3);       /* each primary mapped once, zero copy afterwards */
    CHECK_EQ(n_clean_map, 3);
    CHECK_EQ(n_clean_each, 0);
    CHECK_EQ(E.n_busy, 0);      /* never a second swap at the DCP */
    CHECK_EQ(E.n_show_bad_slot, 0);
    CHECK_EQ(x.reuse_on_panel, 0);
    CHECK_EQ(x.order_bad, 0);
    CHECK_EQ(x.copies, 0);
    CHECK(x.m.live);
    CHECK_EQ(x.m.n_coalesced, 0);
    /* a vblank just after the tick: displayed after the next tick, so every other tick flips (60 flips/s), still in order and never on the panel */
    fdx_start(&x, 2, CAPS_079, 300);
    fdx_run(&x, 1000000);
    CHECK(x.flips_done >= 55 && x.flips_done <= 125);
    CHECK_EQ(x.reuse_on_panel, 0);
    CHECK_EQ(x.order_bad, 0);
    CHECK_EQ(E.n_busy, 0);
    /* the 068 image (no EL2 latch): the KMD waits one period after done */
    fdx_start(&x, 3, 0x9u, 3000);
    fdx_run(&x, 1000000);
    CHECK(x.flips_done >= 40);
    CHECK_EQ(x.reuse_on_panel, 0);
    CHECK_EQ(x.order_bad, 0);
}

TEST(fflip_compressed_primary_goes_to_the_boot_framebuffer_and_back)
{
    struct fdx x;

    memset(&x, 0, sizeof x);
    fdx_start(&x, 3, CAPS_079, 3000);
    /* buffers 0, 1 linear, 2 compressed: every third flip is a 2A copy into the boot framebuffer */
    x.layout_of[2] = AGX_LAYOUT_COMPRESSED;
    fdx_run(&x, 1000000);
    CHECK(x.flips_done >= 60);
    CHECK(x.copies >= x.flips_done / 3 - 1);
    CHECK_EQ(E.n_map, 2);        /* the compressed one is never mapped */
    CHECK(x.m.n_boot >= x.flips_done / 3 - 1); /* the panel went to the boot framebuffer for each of them */
    CHECK_EQ(x.order_bad, 0);
    CHECK_EQ(x.reuse_on_panel, 0);
    CHECK_EQ(E.n_busy, 0);
    CHECK(x.m.live);
}

TEST(fflip_refusal_ends_2b_on_the_boot_framebuffer_and_every_flip_is_still_reported)
{
    struct fdx x;
    unsigned before;

    fdx_start(&x, 3, CAPS_079, 3000);
    E.refuse_at = 6;
    fdx_run(&x, 500000);
    CHECK(!x.m.live);
    CHECK(x.m.boot_ok);
    CHECK_EQ(E.panel, AGX_DFLIP_SLOT_BOOT);
    before = x.flips_done;
    fdx_run(&x, 500000);
    CHECK(x.flips_done > before + 50); /* dxgkrnl's flips go on as 2A copies */
    CHECK(x.copies >= x.flips_done - before);
    CHECK_EQ(x.order_bad, 0);
    CHECK(strstr(x.m.off_why, "FAIL") != NULL);
    /* the service dies: 2B ends, the boot framebuffer cannot be confirmed, frames still reported */
    fdx_start(&x, 3, CAPS_079, 3000);
    fdx_run(&x, 100000);
    E.dead = 1;
    fdx_run(&x, 300000);
    CHECK(!x.m.live);
    CHECK(!x.m.boot_ok);
    before = x.flips_done;
    fdx_run(&x, 300000);
    CHECK(x.flips_done > before + 20);
    CHECK_EQ(x.order_bad, 0);
    /* a stall: the swap never displays */
    fdx_start(&x, 3, CAPS_079, 3000);
    fdx_run(&x, 100000);
    E.sw_disp = ~0ull >> 1;
    fdx_run(&x, 700000);
    CHECK(!x.m.live);
    CHECK(strstr(x.m.off_why, "STALL") != NULL);
}

/* DM3 166: the service died while the panel was on the boot framebuffer and nothing was in flight; the next new primary's MAP got "no session" and 2B stayed on */
TEST(fflip_map_refused_by_a_dead_service_ends_2b)
{
    struct fdx x;
    struct agx_fflip_frame f;
    struct agx_fflip_out o;

    fdx_start(&x, 3, CAPS_079, 3000);
    fdx_run(&x, 100000);
    for (int i = 0; i < 40 && agx_fflip_to_boot(&x.m, E.now) == AGX_DFLIP_E_BUSY; i++)
        E.now += 1000;
    for (int i = 0; i < 40 && (E.panel != AGX_DFLIP_SLOT_BOOT || x.m.infl); i++) {
        E.now += 1000;
        agx_fflip_run(&x.m, E.now, x.fence_done, &o);
    }
    agx_fflip_reported(&x.m, E.now);
    CHECK(x.m.live);
    E.dead = 1;
    f = prim(9, AGX_LAYOUT_LINEAR, 0);
    (void)agx_fflip_frame_in(&x.m, &f, E.now);
    agx_fflip_run(&x.m, E.now, x.fence_done, &o);
    CHECK(o.went_off);
    CHECK(!x.m.live);
    CHECK_EQ(x.m.off_x0, AGX_DFLIP_E_NO_SESSION);
    CHECK(o.copy); /* the frame still goes to the 2A copy */
}

TEST(fflip_fence_holds_the_flip_until_the_render_finished)
{
    struct agx_fflip m;
    struct agx_fflip_frame f = prim(0, AGX_LAYOUT_LINEAR, 10);
    struct agx_fflip_out o;
    const char *why;

    fel2_reset(CAPS_079, 3000);
    CHECK_EQ(agx_fflip_init(&m, &OPS, W, H, 0, 1, 1, 0, &why), AGX_OK);
    E.now = 1000;
    CHECK_EQ(agx_fflip_frame_in(&m, &f, E.now), AGX_FFLIP_ROUTE_SLOT);
    agx_fflip_run(&m, E.now, 9, &o);
    CHECK_EQ(E.n_show, 0);
    CHECK(o.repoll);
    E.now += 1000;
    agx_fflip_run(&m, E.now, 10, &o);
    CHECK_EQ(E.n_show, 1);
    /* a fence that never comes: posted after AGX_FFLIP_FENCE_MAX_US, counted late */
    fel2_reset(CAPS_079, 3000);
    CHECK_EQ(agx_fflip_init(&m, &OPS, W, H, 0, 1, 1, 0, &why), AGX_OK);
    E.now = 1000;
    (void)agx_fflip_frame_in(&m, &f, E.now);
    agx_fflip_run(&m, E.now, 0, &o);
    E.now += AGX_FFLIP_FENCE_MAX_US + 1;
    agx_fflip_run(&m, E.now, 0, &o);
    CHECK_EQ(E.n_show, 1);
    CHECK_EQ(m.n_fence_late, 1);
    /* fence off: posted at once */
    fel2_reset(CAPS_079, 3000);
    CHECK_EQ(agx_fflip_init(&m, &OPS, W, H, 0, 1, 0, 1, &why), AGX_OK);
    E.now = 1000;
    (void)agx_fflip_frame_in(&m, &f, E.now);
    agx_fflip_run(&m, E.now, 0, &o);
    CHECK_EQ(E.n_show, 1);
    CHECK_EQ(n_clean_each, 1); /* DisplayFullClean 1: the cache hook before every SHOW */
}

TEST(fflip_more_primaries_than_slots_evict_but_never_the_panel)
{
    struct fdx x;
    struct agx_fflip_out o;

    fdx_start(&x, 12, CAPS_079, 3000);
    fdx_run(&x, 1000000);
    CHECK(x.flips_done >= 110);
    CHECK(E.n_map >= 12);
    CHECK(x.m.n_evict >= 4);
    CHECK_EQ(E.n_unmap_refused, 0);
    CHECK_EQ(E.n_map_refused, 0);
    CHECK_EQ(x.reuse_on_panel, 0);
    CHECK_EQ(x.order_bad, 0);
    /* stop: the boot framebuffer first, then every slot unmapped */
    for (int i = 0; i < 40 && agx_fflip_to_boot(&x.m, E.now) == AGX_DFLIP_E_BUSY; i++)
        E.now += 1000;
    for (int i = 0; i < 40 && E.panel != AGX_DFLIP_SLOT_BOOT; i++) {
        E.now += 1000;
        agx_fflip_run(&x.m, E.now, x.fence_done, &o);
    }
    CHECK_EQ(E.panel, AGX_DFLIP_SLOT_BOOT);
    CHECK_EQ(agx_fflip_unmap_all(&x.m), 0);
    for (unsigned s = 0; s < 8; s++)
        CHECK(!E.mapped[s]);
}

/* ---- DISPLAY.md 19 (132): the scan-out guard ---- */
/* one primary shown with zero copy: the panel scans slot 0 at prim(i).pa */
static void guard_show_one(struct agx_fflip *m, unsigned i)
{
    const char *why = "";
    struct agx_fflip_frame f = prim(i, AGX_LAYOUT_LINEAR, 0);
    struct agx_fflip_out o;

    fel2_reset(CAPS_079, 3000);
    CHECK_EQ(agx_fflip_init(m, &OPS, W, H, 0, 1, 0, 0, &why), AGX_OK);
    E.now = 1000;
    (void)agx_fflip_frame_in(m, &f, E.now);
    for (int k = 0; k < 40 && !(m->shown_valid && m->panel == 0); k++) {
        E.now += 1000;
        agx_fflip_run(m, E.now, ~0ull, &o);
        agx_fflip_reported(m, E.now);
    }
}

/* run in 1 ms steps until the guard says left (or 100 ms) */
static unsigned guard_until_left(struct agx_fflip *m, struct agx_fflip_out *o)
{
    unsigned k;

    for (k = 0; k < 100 && !agx_fflip_left(m); k++) {
        E.now += 1000;
        agx_fflip_run(m, E.now, ~0ull, o);
        agx_fflip_reported(m, E.now);
    }
    return k;
}

TEST(fflip_guard_window_names_what_the_panel_scans)
{
    struct agx_fflip m;
    struct agx_fflip_win w;
    const struct agx_fflip_frame f = prim(0, AGX_LAYOUT_LINEAR, 0);
    const struct agx_fflip_frame g = prim(1, AGX_LAYOUT_LINEAR, 0);

    guard_show_one(&m, 0);
    CHECK_EQ(E.panel, 0);
    agx_fflip_window(&m, &w);
    CHECK_EQ(w.n, 1u);
    CHECK(w.h[0] == f.h && w.pa[0] == f.pa);
    /* GONE: the shown allocation by handle, or any overlap of its memory */
    CHECK(agx_fflip_win_hit(&w, AGX_FFLIP_GONE, f.h, 0, 0));
    CHECK(agx_fflip_win_hit(&w, AGX_FFLIP_GONE, NULL, f.pa + 0x100000, 0x10000));
    CHECK(!agx_fflip_win_hit(&w, AGX_FFLIP_GONE, g.h, g.pa, 0x10000));
    /* REUSE: the range given to another allocation; the shown one mapping its own pages is no hit */
    CHECK(agx_fflip_win_hit(&w, AGX_FFLIP_REUSE, g.h, f.pa + 0x1000000, 0x10000));
    CHECK(agx_fflip_win_hit(&w, AGX_FFLIP_REUSE, NULL, f.pa, 0x4000));
    CHECK(!agx_fflip_win_hit(&w, AGX_FFLIP_REUSE, f.h, f.pa, 0x1d74000));
    CHECK(!agx_fflip_win_hit(&w, AGX_FFLIP_REUSE, g.h, f.pa + 0x1d74000, 0x10000)); /* just past the mapped range */
    /* the pending slot flip is in the window too */
    (void)agx_fflip_frame_in(&m, &g, E.now);
    agx_fflip_window(&m, &w);
    CHECK_EQ(w.n, 2u);
    CHECK(agx_fflip_win_hit(&w, AGX_FFLIP_GONE, g.h, 0, 0));
}

TEST(fflip_guard_null_flip_puts_the_boot_framebuffer_on_the_panel_and_reports_the_null_address)
{
    struct agx_fflip m;
    struct agx_fflip_out o;
    const struct agx_fflip_frame f = prim(0, AGX_LAYOUT_LINEAR, 0);
    unsigned k;

    guard_show_one(&m, 0);
    CHECK_EQ(E.panel, 0);
    CHECK_EQ(m.shown_addr, f.addr);
    agx_fflip_null(&m, 0, E.now);
    CHECK(!agx_fflip_left(&m));
    k = guard_until_left(&m, &o);
    CHECK(k < 30);                         /* one SHOW of the boot framebuffer: about one period */
    CHECK_EQ(E.panel, AGX_DFLIP_SLOT_BOOT);
    CHECK_EQ(m.shown_slot, AGX_DFLIP_SLOT_BOOT);
    CHECK_EQ(m.shown_addr, 0);              /* dxgkrnl's NULL address is what the vsync reports now */
    CHECK(m.shown_frame.h == NULL);         /* Visibility 1 cannot bring it back */
    CHECK_EQ(m.n_null, 1u);
    CHECK_EQ(m.n_left, 1u);
    /* the slot of the old primary is unmapped once off the panel, and a new flip of the same memory maps it again (first-MAP clean included) */
    CHECK(!E.mapped[0]);
    CHECK_EQ(m.n_stale_unmaps, 1u);
    (void)agx_fflip_frame_in(&m, &f, E.now);
    for (int i = 0; i < 40 && E.panel != 0; i++) {
        E.now += 1000;
        agx_fflip_run(&m, E.now, ~0ull, &o);
        agx_fflip_reported(&m, E.now);
    }
    CHECK_EQ(E.panel, 0);
    CHECK_EQ(n_clean_map, 2u);
}

TEST(fflip_guard_moved_or_reused_memory_leaves_the_panel_before_anything_else_is_shown)
{
    struct agx_fflip m;
    struct agx_fflip_out o;
    const struct agx_fflip_frame f = prim(0, AGX_LAYOUT_LINEAR, 0);
    const struct agx_fflip_frame g = prim(1, AGX_LAYOUT_LINEAR, 0);
    unsigned shows;

    /* the shown allocation is evicted (GONE by handle): the boot framebuffer, the slot stale, dxgkrnl's address unchanged */
    guard_show_one(&m, 0);
    agx_fflip_leave(&m, f.h, 0, 0, "evicted", E.now);
    (void)guard_until_left(&m, &o);
    CHECK_EQ(E.panel, AGX_DFLIP_SLOT_BOOT);
    CHECK_EQ(m.shown_addr, f.addr);
    CHECK(!E.mapped[0]);
    /* a flip in flight when the guard trips: it completes, then the boot framebuffer, and a later pending flip waits for that */
    guard_show_one(&m, 0);
    (void)agx_fflip_frame_in(&m, &g, E.now);
    agx_fflip_run(&m, E.now, ~0ull, &o);          /* g is now at the DCP */
    CHECK(m.infl && E.busy);
    agx_fflip_leave(&m, NULL, f.pa + 0x200000, 0x10000, "range given to another allocation", E.now);
    shows = E.n_show;
    (void)agx_fflip_frame_in(&m, &f, E.now);      /* dxgkrnl's next flip arrives meanwhile */
    (void)guard_until_left(&m, &o);
    CHECK_EQ(E.panel, AGX_DFLIP_SLOT_BOOT);
    CHECK_EQ(E.n_show, shows + 1);                /* only the boot framebuffer went out before the guard was done */
    CHECK(E.mapped[1]);                           /* g's memory was not touched: its slot stays */
    /* the pending flip of f was resolved against the old memory: it is posted as a boot flip (2A), not a SHOW of the stale slot */
    for (int i = 0; i < 40 && m.pend; i++) {
        E.now += 1000;
        agx_fflip_run(&m, E.now, ~0ull, &o);
        agx_fflip_reported(&m, E.now);
    }
    CHECK(!m.pend);
    CHECK_EQ(E.panel, AGX_DFLIP_SLOT_BOOT);
    CHECK_EQ(E.n_show_bad_slot, 0u);
    CHECK_EQ(E.n_unmap_refused, 0u);
    /* an untouched primary's flip that arrives during the guard waits until the panel reached the boot framebuffer */
    guard_show_one(&m, 0);
    {
        const struct agx_fflip_frame k2 = prim(2, AGX_LAYOUT_LINEAR, 0);
        const unsigned maps = E.n_map;

        agx_fflip_leave(&m, f.h, 0, 0, "evicted", E.now);
        (void)agx_fflip_frame_in(&m, &k2, E.now);
        (void)guard_until_left(&m, &o);
        CHECK_EQ(E.panel, AGX_DFLIP_SLOT_BOOT);
        CHECK_EQ(E.n_map, maps);                  /* nothing else was mapped or shown first */
        for (int i = 0; i < 40 && E.panel == AGX_DFLIP_SLOT_BOOT; i++) {
            E.now += 1000;
            agx_fflip_run(&m, E.now, ~0ull, &o);
            agx_fflip_reported(&m, E.now);
        }
        CHECK(E.panel < 8 && E.mapped[E.panel] && E.pa[E.panel] == k2.pa); /* then it is shown */
    }
    /* 2B already off: the guard returns at once (nothing more can move the panel) */
    guard_show_one(&m, 0);
    E.dead = 1;
    agx_fflip_run(&m, E.now, ~0ull, &o);
    agx_fflip_leave(&m, f.h, 0, 0, "evicted", E.now);
    CHECK(guard_until_left(&m, &o) <= 2u);   /* the refused SHOW ends 2B, the next run lets the guard go */
    CHECK(!m.live);
}

TEST(fflip_guard_in_a_running_dwm_flip_loop_never_lets_the_panel_scan_freed_memory)
{
    struct fdx x;
    struct agx_fflip_out o;
    struct agx_fflip_win w;

    fdx_start(&x, 3, CAPS_079, 3000);
    fdx_run(&x, 200000);
    CHECK(x.flips_done >= 20);
    /* dxgkrnl destroys the buffer on the panel (as if it had flipped away and we missed it) */
    agx_fflip_window(&x.m, &w);
    CHECK(w.n >= 1u);
    {
        const uint64_t gone_pa = w.pa[0];

        agx_fflip_leave(&x.m, w.h[0], w.pa[0], w.bytes[0], "DestroyAllocation", E.now);
        (void)guard_until_left(&x.m, &o);
        CHECK_EQ(E.panel, AGX_DFLIP_SLOT_BOOT);
        E.now += 1000;
        agx_fflip_run(&x.m, E.now, ~0ull, &o); /* the stale slot is unmapped once it is off the panel */
        for (unsigned s = 0; s < 8; s++)
            CHECK(!(E.mapped[s] && E.pa[s] == gone_pa));
        CHECK(x.m.n_stale_unmaps >= 1u);
    }
    /* the loop goes on: later flips are shown again, and no reported address is out of order */
    fdx_run(&x, 200000);
    CHECK(x.flips_done >= 30);
    CHECK_EQ(x.order_bad, 0u);
    CHECK_EQ(x.reuse_on_panel, 0u);
    CHECK_EQ(E.n_show_bad_slot, 0u);
}

/* 140c (defect 2 of 140b): the frame fence decides the flip rate. kmtflip's flips came at 9.3/s with "fence wait 7320 late 89": the glue's done count stayed 2 below the
 * submitted count after the boot's engine reset, so every flip waited out AGX_FFLIP_FENCE_MAX_US. With the marks met (the queue's own counters) the 3-buffer loop runs at
 * the panel's 120 Hz with no late flip; a permanent gap of 2 reproduces the 140b rate. */
TEST(fflip_fence_marks_met_flip_at_every_vsync_a_permanent_gap_costs_100_ms_each)
{
    struct fdx x;
    unsigned f0;

    fdx_start(&x, 3, CAPS_079, 3000);
    x.fence_sub = 20;
    x.fence_done = 20; /* every render request released */
    fdx_run(&x, 100000);
    f0 = x.flips_done;
    fdx_run(&x, 1000000);
    CHECK(x.flips_done - f0 >= 110u);
    CHECK_EQ(x.m.n_fence_late, 0u);
    CHECK_EQ(x.order_bad, 0u);

    fdx_start(&x, 3, CAPS_079, 3000);
    x.fence_sub = 20;
    x.fence_done = 18; /* 140b: two aborted requests never counted done */
    fdx_run(&x, 100000);
    f0 = x.flips_done;
    fdx_run(&x, 1000000);
    CHECK(x.flips_done - f0 <= 12u);
    CHECK(x.m.n_fence_late >= 8u);
}

/* 140c (defect 1 of 140b): a destroyed primary leaves every reference of the machine before its memory is freed. The window knows the handles of the shown frame, the flip in
 * flight and the pending flip; agx_fflip_forget drops them: the shown frame is never re-shown, a pending flip of the freed memory goes to the boot framebuffer without a
 * description (nothing is copied from it) and its address is still reported. */
TEST(fflip_forget_drops_every_reference_to_a_destroyed_primary)
{
    struct agx_fflip m;
    struct agx_fflip_win w;
    struct agx_fflip_out o;
    const struct agx_fflip_frame f = prim(0, AGX_LAYOUT_LINEAR, 0);
    const struct agx_fflip_frame g = prim(1, AGX_LAYOUT_LINEAR, 10);
    const char *why;
    unsigned k, shows;

    fel2_reset(CAPS_079, 3000);
    CHECK_EQ(agx_fflip_init(&m, &OPS, W, H, 0, 1, 1, 0, &why), AGX_OK);
    E.now = 1000;
    CHECK_EQ(agx_fflip_frame_in(&m, &f, E.now), AGX_FFLIP_ROUTE_SLOT);
    for (k = 0; k < 40 && !(m.shown_valid && m.shown_addr == f.addr); k++) {
        E.now += 1000;
        agx_fflip_run(&m, E.now, 0, &o);
    }
    CHECK_EQ(m.shown_addr, f.addr);
    agx_fflip_reported(&m, E.now);
    /* g is latched, its fence not reached: pending */
    CHECK_EQ(agx_fflip_frame_in(&m, &g, E.now), AGX_FFLIP_ROUTE_SLOT);
    agx_fflip_run(&m, E.now, 0, &o);
    CHECK(m.pend);
    agx_fflip_window(&m, &w);
    CHECK(agx_fflip_win_knows(&w, f.h));
    CHECK(agx_fflip_win_knows(&w, g.h));
    CHECK(!agx_fflip_win_knows(&w, (const void *)(uintptr_t)0x9999));
    CHECK(!agx_fflip_win_knows(&w, NULL));
    /* g destroyed while pending: the pending flip goes to the boot framebuffer, with no description */
    agx_fflip_forget(&m, g.h);
    CHECK(m.pend);
    CHECK_EQ(m.pf.desc_ok, 0);
    agx_fflip_window(&m, &w);
    CHECK(!agx_fflip_win_knows(&w, g.h));
    shows = E.n_show;
    E.now += 1000;
    agx_fflip_run(&m, E.now, 10, &o);
    CHECK_EQ(E.n_show, shows + 1u);
    CHECK(o.copy);
    CHECK_EQ(o.copy_frame.desc_ok, 0);
    CHECK(o.copy_frame.h == NULL);
    for (k = 0; k < 40 && !(m.shown_valid && m.shown_addr == g.addr); k++) {
        E.now += 1000;
        agx_fflip_run(&m, E.now, 10, &o);
    }
    CHECK_EQ(m.shown_addr, g.addr); /* dxgkrnl still gets the address of its flip */
    CHECK_EQ(E.panel, AGX_DFLIP_SLOT_BOOT);
    /* the shown frame of a destroyed primary is never shown again */
    fel2_reset(CAPS_079, 3000);
    CHECK_EQ(agx_fflip_init(&m, &OPS, W, H, 0, 1, 1, 0, &why), AGX_OK);
    E.now = 1000;
    (void)agx_fflip_frame_in(&m, &f, E.now);
    for (k = 0; k < 40 && !(m.shown_valid && m.shown_addr == f.addr); k++) {
        E.now += 1000;
        agx_fflip_run(&m, E.now, 0, &o);
    }
    agx_fflip_reported(&m, E.now);
    agx_fflip_window(&m, &w);
    CHECK(agx_fflip_win_hit(&w, AGX_FFLIP_GONE, f.h, 0, 0));
    agx_fflip_leave(&m, f.h, 0, 0, "DestroyAllocation", E.now); /* the flip thread's order: the leave matches by handle first, then the machine forgets it */
    agx_fflip_forget(&m, f.h);
    (void)guard_until_left(&m, &o);
    CHECK_EQ(E.panel, AGX_DFLIP_SLOT_BOOT);
    CHECK(m.shown_frame.h == NULL);
    CHECK_EQ(m.shown_frame.desc_ok, 0);
    agx_fflip_window(&m, &w);
    CHECK(!agx_fflip_win_knows(&w, f.h));
    CHECK(!agx_fflip_win_hit(&w, AGX_FFLIP_GONE, f.h, 0, 0));
}

/* MPO3.md: a flip of plane 0 through SetVidPnSourceAddressWithMultiPlaneOverlay3 carries its PresentId through the machine: the vsync reports the address and the PresentId of the
 * frame on the panel, a disabled plane 0 (DisableMPOPlanes) is the NULL flip with its own PresentId */
TEST(fflip_mpo3_present_id_follows_the_shown_frame_and_the_null_flip)
{
    struct agx_fflip m;
    struct agx_fflip_out o;
    struct agx_fflip_frame g = prim(1, AGX_LAYOUT_LINEAR, 0);
    unsigned k;

    guard_show_one(&m, 0);                  /* a SetVidPnSourceAddress frame: PresentId 0 */
    agx_fflip_run(&m, E.now, ~0ull, &o);
    CHECK(o.report_valid);
    CHECK_EQ(o.report_pid, 0u);
    g.pid = 0x1234;
    (void)agx_fflip_frame_in(&m, &g, E.now);
    for (k = 0; k < 60 && !(m.panel == 1 && o.report_addr == g.addr); k++) {
        E.now += 1000;
        agx_fflip_run(&m, E.now, ~0ull, &o);
        agx_fflip_reported(&m, E.now);
    }
    CHECK_EQ(E.panel, 1);
    CHECK_EQ(o.report_addr, g.addr);
    CHECK_EQ(o.report_pid, 0x1234u);
    agx_fflip_null_pid(&m, 0, 0x1235, E.now);
    k = guard_until_left(&m, &o);
    CHECK(k < 30);
    agx_fflip_run(&m, E.now, ~0ull, &o);
    CHECK_EQ(E.panel, AGX_DFLIP_SLOT_BOOT);
    CHECK_EQ(o.report_addr, 0);
    CHECK_EQ(o.report_pid, 0x1235u);
    CHECK_EQ(m.shown_frame.pid, 0x1235u);
}
