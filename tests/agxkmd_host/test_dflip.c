// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 10 (068): display stage 2B, the pure part (core/agx_dflip.c): the flip service's ABI as agxkmd encodes and decodes it, the two-buffer plan of the
 * display-only present, the latency histogram, the vsync period and the self-test checkerboard. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_dflip.h"

#define W 3456u
#define H 2234u

static void probe_regs(uint64_t r[6], uint64_t caps, uint64_t ver_hz)
{
    r[0] = caps;
    r[1] = 8;
    r[2] = 148;
    r[3] = (uint64_t)W | ((uint64_t)H << 32);
    r[4] = 13824;
    r[5] = ver_hz;
}

TEST(dflip_abi_numbers_are_the_monitors)
{
    /* openboot/src/el2_guest_cfg.h EL2_HVC_FID_DCP_FLIP and dcp_flip.h: FID, INTID, the boot slot, BGRA, ops, caps, events, errors */
    CHECK_EQ(AGX_DFLIP_FID, 0xC6000007u);
    CHECK_EQ(AGX_DFLIP_INTID, 148);
    CHECK_EQ(AGX_DFLIP_SLOT_BOOT, 0xff);
    CHECK_EQ(AGX_DFLIP_FMT_BGRA, 2);
    CHECK_EQ(AGX_DFLIP_OP_SHOW, 3);
    CHECK_EQ(AGX_DFLIP_OP_STATUS, 4);
    CHECK_EQ(AGX_DFLIP_OP_IRQ, 5);
    CHECK_EQ(AGX_DFLIP_CAP_IRQ, 8);
    CHECK_EQ(AGX_DFLIP_EV_DEAD, 4);
    CHECK_EQ(AGX_DFLIP_E_NO_SESSION, -5);
    CHECK_EQ(AGX_DFLIP_MAX_BYTES, 64ull << 20);
}

TEST(dflip_probe_accepts_the_live_service_and_reads_the_refresh)
{
    uint64_t r[6];
    struct agx_dflip_probe p;
    const char *why = NULL;

    probe_regs(r, AGX_DFLIP_CAP_SHOW | AGX_DFLIP_CAP_IRQ, 1);
    CHECK_EQ(agx_dflip_probe_parse(0, r, W, H, &p, &why), AGX_OK);
    CHECK_EQ(p.slots, 8);
    CHECK_EQ(p.intid, 148);
    CHECK_EQ(p.w, W);
    CHECK_EQ(p.h, H);
    CHECK_EQ(p.stride, 13824);
    CHECK_EQ(p.hz, 0);
    CHECK_EQ(agx_dflip_refresh(&p, 0), 60); /* EL2 kept the boot mode */
    probe_regs(r, AGX_DFLIP_CAP_SHOW, 1u | (120u << 16));
    CHECK_EQ(agx_dflip_probe_parse(0, r, W, H, &p, &why), AGX_OK);
    CHECK_EQ(p.version, 1);
    CHECK_EQ(p.hz, 120);
    CHECK_EQ(agx_dflip_refresh(&p, 0), 120);
    CHECK_EQ(agx_dflip_refresh(&p, 60), 60); /* the registry wins */
    CHECK_EQ(agx_dflip_refresh(&p, 75), 120); /* only 60 or 120 */
    CHECK_EQ(agx_dflip_refresh(NULL, 0), 60);
}

TEST(dflip_probe_refusals_mean_the_copy_path)
{
    uint64_t r[6];
    struct agx_dflip_probe p;
    const char *why = NULL;

    probe_regs(r, AGX_DFLIP_CAP_SHOW, 1);
    CHECK_EQ(agx_dflip_probe_parse(AGX_DFLIP_E_NOT_SUPPORTED, r, W, H, &p, &why), AGX_EINVAL); /* an image without OB_DCP_FLIP */
    CHECK(strstr(why, "not supported") != NULL);
    probe_regs(r, 0, 1);
    CHECK_EQ(agx_dflip_probe_parse(0, r, W, H, &p, &why), AGX_EINVAL); /* caps 0: no session */
    probe_regs(r, AGX_DFLIP_CAP_SHOW, 2);
    CHECK_EQ(agx_dflip_probe_parse(0, r, W, H, &p, &why), AGX_EINVAL); /* another version */
    probe_regs(r, AGX_DFLIP_CAP_SHOW, 1);
    CHECK_EQ(agx_dflip_probe_parse(0, r, 3024, 1964, &p, &why), AGX_EINVAL); /* not the boot mode */
    probe_regs(r, AGX_DFLIP_CAP_SHOW, 1);
    r[1] = 1;
    CHECK_EQ(agx_dflip_probe_parse(0, r, W, H, &p, &why), AGX_EINVAL);
    CHECK_EQ(agx_dflip_probe_parse(0, NULL, W, H, &p, &why), AGX_EINVAL);
}

TEST(dflip_show_and_map_arguments_and_surface_size)
{
    uint64_t a[5];

    agx_dflip_show_args(1, W, H, 13824, a);
    CHECK_EQ(a[0], 1);
    CHECK_EQ(a[1], (uint64_t)W | ((uint64_t)H << 16) | (2ull << 32));
    CHECK_EQ(a[2], 13824);
    CHECK_EQ(a[3], 0);
    CHECK_EQ(a[4], 0);
    agx_dflip_show_args(AGX_DFLIP_SLOT_BOOT, W, H, 13824, a);
    CHECK_EQ(a[0], 0xff);
    agx_dflip_map_args(0, 0x812340000ull, 0x1d78000ull, a);
    CHECK_EQ(a[0], 0);
    CHECK_EQ(a[1], 0x812340000ull);
    CHECK_EQ(a[2], 0x1d78000ull);
    CHECK_EQ(agx_dflip_stride(W), 13824);
    CHECK_EQ(agx_dflip_stride(3), 64);
    /* 13824 x 2234 = 30882816, rounded up to 16 KiB = 30883840 (1885 pages): under the 4096-page slot */
    CHECK_EQ(agx_dflip_surface_bytes(W, H, 13824), 30883840ull);
    CHECK_EQ(agx_dflip_surface_bytes(W, H, 13800), 0); /* not 64-aligned */
    CHECK_EQ(agx_dflip_surface_bytes(W, H, 13760), 0); /* below w x 4 */
    CHECK_EQ(agx_dflip_surface_bytes(4096, 4096, 16384), 64ull << 20); /* exactly one 64 MiB slot */
    CHECK_EQ(agx_dflip_surface_bytes(4096, 4097, 16384), 0);           /* one row more: above the slot */
}

TEST(dflip_status_decode)
{
    uint64_t r[6] = {7, 6, 1u | (0x13000002ull << 8), 123456789ull, 1, AGX_DFLIP_EV_DONE};
    struct agx_dflip_status s;

    agx_dflip_status_decode(r, &s);
    CHECK_EQ(s.seq_sub, 7);
    CHECK_EQ(s.seq_done, 6);
    CHECK_EQ(s.state, AGX_DFLIP_ST_BUSY);
    CHECK_EQ(s.err, 0x13000002u);
    CHECK_EQ(s.t_done_us, 123456789ull);
    CHECK_EQ(s.shown, 1);
    CHECK_EQ(s.events, AGX_DFLIP_EV_DONE);
}

static struct agx_fb_rect R(int l, int t, int r, int b)
{
    struct agx_fb_rect x = {l, t, r, b};
    return x;
}

/* 075: the per-buffer damage. With two buffers the back holds frame N-2: it must get frame N-1's rectangles and frame N's, never only frame N's (the maintainer's "jump back") */
TEST(dflip_ring_two_buffers_back_gets_the_previous_and_current_rects)
{
    struct agx_dflip_ring r;
    struct agx_fb_rect f1 = R(0, 0, 10, 10), f2 = R(20, 20, 30, 30), f3 = R(40, 40, 50, 50), out[2 * AGX_DFLIP_DMG];
    _Bool all;
    uint8_t s;

    agx_dflip_ring_init(&r, 2);
    CHECK_EQ(r.nbuf, 2);
    CHECK_EQ(r.front, AGX_DFLIP_SLOT_BOOT);
    s = agx_dflip_ring_pick(&r);
    CHECK_EQ(s, 0);
    CHECK_EQ(agx_dflip_ring_plan(&r, s, &f1, 1, 0, out, 128, &all), 0);
    CHECK(all); /* never written */
    agx_dflip_ring_written(&r, s, &f1, 1, 0);
    CHECK_EQ(r.pending, 0);
    agx_dflip_ring_posted(&r, 0);
    CHECK_EQ(r.pending, AGX_DFLIP_NONE);
    /* two buffers, flip in flight to 0, boot on screen: slot 1 is free (the boot framebuffer is not ours) */
    CHECK_EQ(agx_dflip_ring_pick(&r), 1);
    agx_dflip_ring_done(&r, 1000, 9000);
    CHECK_EQ(r.front, 0);
    s = agx_dflip_ring_pick(&r);
    CHECK_EQ(s, 1);
    CHECK_EQ(agx_dflip_ring_plan(&r, s, &f2, 1, 0, out, 128, &all), 0);
    CHECK(all); /* never written */
    agx_dflip_ring_written(&r, 1, &f2, 1, 0);
    agx_dflip_ring_posted(&r, 1);
    /* flip to 1 in flight, 0 is the front: no slot with two buffers */
    CHECK_EQ(agx_dflip_ring_pick(&r), AGX_DFLIP_NONE);
    /* a late frame goes into the slot in flight: not pending (it shows with that flip), slot 0 gains its rectangle */
    agx_dflip_ring_written(&r, 1, &f2, 1, 0);
    CHECK_EQ(r.pending, AGX_DFLIP_NONE);
    CHECK_EQ(r.nd[0], 2);
    r.nd[0] = 1; /* drop the duplicate again for the checks below */
    agx_dflip_ring_done(&r, 2000, 9000);
    CHECK_EQ(r.front, 1);
    CHECK_EQ(r.free_us[0], 11000); /* the panel may scan 0 until the next vblank */
    s = agx_dflip_ring_pick(&r);
    CHECK_EQ(s, 0);
    /* slot 0 holds frame 1: it lacks frame 2 (f2) and frame 3 (f3) */
    CHECK_EQ(agx_dflip_ring_plan(&r, s, &f3, 1, 0, out, 128, &all), 2);
    CHECK(!all);
    CHECK_EQ(out[0].left, 20);
    CHECK_EQ(out[1].left, 40);
    agx_dflip_ring_written(&r, 0, &f3, 1, 0);
    CHECK_EQ(r.nd[0], 0);
    CHECK_EQ(r.nd[1], 1); /* slot 1 (frame 2) lacks f3 only */
    CHECK_EQ(r.dmg[1][0].left, 40);
}

TEST(dflip_ring_three_buffers_carry_two_frames_of_damage)
{
    struct agx_dflip_ring r;
    struct agx_fb_rect f[5] = {R(0, 0, 1, 1), R(10, 0, 11, 1), R(20, 0, 21, 1), R(30, 0, 31, 1), R(40, 0, 41, 1)}, out[2 * AGX_DFLIP_DMG];
    _Bool all;
    uint32_t i;
    uint64_t t = 0;
    uint8_t s, seen[5];

    agx_dflip_ring_init(&r, 3);
    for (i = 0; i < 5; i++) {
        s = agx_dflip_ring_pick(&r);
        CHECK(s < 3);
        CHECK(s != r.front);
        seen[i] = s;
        (void)agx_dflip_ring_plan(&r, s, &f[i], 1, 0, out, 128, &all);
        if (i == 3) {
            /* frame 3 goes into the slot of frame 0: it lacks frames 1, 2 and 3 */
            CHECK(!all);
            CHECK_EQ(agx_dflip_ring_plan(&r, s, &f[i], 1, 0, out, 128, &all), 3);
            CHECK_EQ(out[0].left, 10);
            CHECK_EQ(out[1].left, 20);
            CHECK_EQ(out[2].left, 30);
        }
        agx_dflip_ring_written(&r, s, &f[i], 1, 0);
        agx_dflip_ring_posted(&r, s);
        t += 8333;
        agx_dflip_ring_done(&r, t, agx_dflip_hold_us(120, 1));
    }
    CHECK_EQ(seen[0], 0);
    CHECK_EQ(seen[1], 1);
    CHECK_EQ(seen[2], 2);
    CHECK_EQ(seen[3], 0); /* left the screen two flips ago: free first */
    CHECK_EQ(seen[4], 1);
}

TEST(dflip_ring_scan_hold_and_pick_order)
{
    struct agx_dflip_ring r;
    struct agx_fb_rect a = R(0, 0, 1, 1);

    CHECK_EQ(agx_dflip_hold_us(120, 1), 8833);
    CHECK_EQ(agx_dflip_hold_us(60, 1), 17167);
    CHECK_EQ(agx_dflip_hold_us(0, 2), 2 * 16667 + 500);
    CHECK_EQ(agx_dflip_hold_us(120, 0), 500);
    agx_dflip_ring_init(&r, 3);
    agx_dflip_ring_written(&r, 0, &a, 1, 0);
    agx_dflip_ring_posted(&r, 0);
    agx_dflip_ring_done(&r, 100, 8833);
    agx_dflip_ring_written(&r, 1, &a, 1, 0);
    agx_dflip_ring_posted(&r, 1);
    agx_dflip_ring_done(&r, 200, 8833); /* slot 0 replaced: free at 9033 */
    CHECK_EQ(r.free_us[0], 9033);
    CHECK_EQ(agx_dflip_ring_pick(&r), 2); /* 2 was never on screen: free now, before 0 */
    /* a pending frame (copied, not flipped: the flip in flight was late) is reused for the next frame */
    agx_dflip_ring_written(&r, 2, &a, 1, 0);
    CHECK_EQ(agx_dflip_ring_pick(&r), 2);
    /* the boot framebuffer shown in between, via the ring: 1 replaced, everything stale */
    agx_dflip_ring_posted(&r, AGX_DFLIP_SLOT_BOOT);
    agx_dflip_ring_done(&r, 300, 8833);
    CHECK_EQ(r.front, AGX_DFLIP_SLOT_BOOT);
    CHECK_EQ(r.free_us[1], 9133);
    agx_dflip_ring_invalidate(&r);
    CHECK_EQ(r.pending, AGX_DFLIP_NONE);
    CHECK(r.stale[0] && r.stale[1] && r.stale[2]);
    /* done without a flip in flight changes nothing */
    agx_dflip_ring_done(&r, 400, 8833);
    CHECK_EQ(r.front, AGX_DFLIP_SLOT_BOOT);
    agx_dflip_ring_init(&r, 9);
    CHECK_EQ(r.nbuf, AGX_DFLIP_NBUF_MAX);
    agx_dflip_ring_init(&r, 0);
    CHECK_EQ(r.nbuf, 2);
}

TEST(dflip_ring_falls_back_to_whole_copies)
{
    struct agx_dflip_ring r;
    struct agx_fb_rect many[AGX_DFLIP_RECTS + 1], out[2 * AGX_DFLIP_DMG];
    _Bool all;
    unsigned i;

    for (i = 0; i <= AGX_DFLIP_RECTS; i++)
        many[i] = R((int)i, 0, (int)i + 1, 1);
    agx_dflip_ring_init(&r, 2);
    agx_dflip_ring_written(&r, 0, many, 1, 0);
    agx_dflip_ring_written(&r, 1, many, 1, 0);
    /* a frame with everything changed: the other slot becomes whole */
    agx_dflip_ring_written(&r, 0, NULL, 0, 1);
    CHECK_EQ(agx_dflip_ring_plan(&r, 1, many, 1, 0, out, 128, &all), 0);
    CHECK(all);
    CHECK_EQ(agx_dflip_ring_plan(&r, 0, NULL, 0, 1, out, 128, &all), 0);
    CHECK(all); /* this frame itself changed everything */
    /* more rectangles than one present keeps */
    CHECK_EQ(agx_dflip_ring_plan(&r, 0, many, AGX_DFLIP_RECTS + 1, 0, out, 256, &all), 0);
    CHECK(all);
    /* damage overflow: AGX_DFLIP_DMG rectangles then one more */
    agx_dflip_ring_written(&r, 1, many, 1, 0);
    agx_dflip_ring_written(&r, 0, many, 1, 0); /* 1 lacks 1 rect */
    agx_dflip_ring_written(&r, 0, many, AGX_DFLIP_RECTS - 1, 0);
    CHECK_EQ(r.nd[1], AGX_DFLIP_DMG);
    CHECK(!r.stale[1]);
    agx_dflip_ring_written(&r, 0, many, 1, 0);
    CHECK(r.stale[1]);
    /* the union does not fit the output */
    agx_dflip_ring_written(&r, 1, many, 3, 0);
    agx_dflip_ring_written(&r, 0, many, 3, 0);
    CHECK_EQ(agx_dflip_ring_plan(&r, 1, many, 3, 0, out, 5, &all), 0);
    CHECK(all);
    CHECK_EQ(agx_dflip_ring_plan(&r, 1, many, 3, 0, out, 6, &all), 6);
    CHECK(!all);
    /* a slot out of range */
    CHECK_EQ(agx_dflip_ring_plan(&r, 2, many, 1, 0, out, 128, &all), 0);
    CHECK(all);
}

/* 075: the damage model against pixels: random frames through the ring, every flipped buffer equals the source frame it was built from */
TEST(dflip_ring_pixels_match_the_source_every_flip)
{
    enum { PW = 64, PH = 16 };
    static uint8_t src[PW * PH * 4], buf[3][PW * PH * 4];
    struct agx_dflip_ring r;
    struct agx_fb_rect cur[4], out[2 * AGX_DFLIP_DMG], whole = R(0, 0, PW, PH);
    uint32_t seed = 12345u, frame, nb;
    _Bool all;

    for (nb = 2; nb <= 3; nb++) {
        memset(buf, 0x55, sizeof buf);
        memset(src, 0, sizeof src);
        agx_dflip_ring_init(&r, nb);
        for (frame = 0; frame < 200; frame++) {
            uint32_t n = 1 + (seed % 3u), i, k;
            uint8_t s;

            for (i = 0; i < n; i++) {
                int x, y, w, h, yy, xx;

                seed = seed * 1103515245u + 12345u;
                x = (int)((seed >> 8) % PW);
                y = (int)((seed >> 16) % PH);
                w = 1 + (int)((seed >> 4) % 8u);
                h = 1 + (int)((seed >> 12) % 4u);
                cur[i] = R(x, y, x + w > PW ? PW : x + w, y + h > PH ? PH : y + h);
                for (yy = cur[i].top; yy < cur[i].bottom; yy++)
                    for (xx = cur[i].left; xx < cur[i].right; xx++)
                        src[(yy * PW + xx) * 4] = (uint8_t)(frame + 1u);
            }
            s = agx_dflip_ring_pick(&r);
            CHECK(s < nb);
            k = agx_dflip_ring_plan(&r, s, cur, n, 0, out, 2 * AGX_DFLIP_DMG, &all);
            CHECK_EQ(agx_fb_blit(buf[s], PW * 4, src, PW * 4, PW, PH, all ? &whole : out, all ? 1u : k), AGX_OK);
            agx_dflip_ring_written(&r, s, cur, n, 0);
            CHECK(memcmp(buf[s], src, sizeof src) == 0);
            agx_dflip_ring_posted(&r, s);
            agx_dflip_ring_done(&r, frame * 8333u, 0);
        }
    }
}

TEST(dflip_tick_targets_do_not_drift_and_skip_missed)
{
    uint64_t k = 0, d;
    uint32_t skipped = 0, i;

    CHECK_EQ(agx_dflip_tick_target(1000, 120, 0), 1000);
    CHECK_EQ(agx_dflip_tick_target(1000, 120, 3), 1000 + 250000);      /* 3 / 120 s exactly */
    CHECK_EQ(agx_dflip_tick_target(0, 120, 120000), 10000000ull * 1000); /* 1000 s, no drift */
    CHECK_EQ(agx_dflip_tick_target(0, 60, 1), 166666);
    /* tick 1 fired 300 us late: the next target stays on the grid */
    k = 1;
    d = agx_dflip_tick_next(83333 + 3000, 0, 120, &k, &skipped);
    CHECK_EQ(k, 2);
    CHECK_EQ(d, 166666 - 86333);
    CHECK_EQ(skipped, 0);
    /* a tick 2.5 periods late: two targets passed over */
    k = 1;
    d = agx_dflip_tick_next(83333 + 2 * 83333 + 40000, 0, 120, &k, &skipped);
    CHECK_EQ(k, 4);
    CHECK_EQ(skipped, 2);
    CHECK_EQ(d, 333333 - (83333 + 2 * 83333 + 40000));
    /* exactly on a target: the next one */
    k = 0;
    skipped = 0;
    d = agx_dflip_tick_next(83333, 0, 120, &k, &skipped);
    CHECK_EQ(k, 2);
    CHECK_EQ(skipped, 1);
    CHECK(d >= 1);
    /* 10000 ticks on time: the sum of intervals is exact */
    k = 0;
    for (i = 0; i < 10000; i++)
        (void)agx_dflip_tick_next(agx_dflip_tick_target(0, 120, k), 0, 120, &k, NULL);
    CHECK_EQ(agx_dflip_tick_target(0, 120, k), 10000ull * 10000000ull / 120);
    CHECK_EQ(agx_dflip_ticks_100ns(24000000ull * 86400ull * 400ull + 12, 24000000ull), 10000000ull * 86400ull * 400ull + 5); /* 400 days at 24 MHz */
    CHECK_EQ(agx_dflip_ticks_100ns(5, 0), 0);
}

TEST(dflip_pace_histogram_and_line)
{
    struct agx_dflip_pace p;
    char b[512], small[8];

    memset(&p, 0, sizeof p);
    agx_dflip_pace_add(&p, 8333);
    agx_dflip_pace_add(&p, 8333);
    agx_dflip_pace_add(&p, 16667);
    agx_dflip_pace_add(&p, 500);
    agx_dflip_pace_add(&p, 40000);
    CHECK_EQ(p.n, 5);
    CHECK_EQ(p.min_us, 500);
    CHECK_EQ(p.max_us, 40000);
    CHECK_EQ(p.b[0], 1);  /* < 1 ms */
    CHECK_EQ(p.b[4], 2);  /* 8.0 - 8.667 ms: 120 Hz */
    CHECK_EQ(p.b[9], 1);  /* 16.333 - 17.0: 60 Hz */
    CHECK_EQ(p.b[13], 1); /* >= 33.3 */
    CHECK(agx_dflip_pace_line(b, sizeof b, "vsync", &p) == strlen(b));
    CHECK_EQ(agx_dflip_pace_line(small, sizeof small, "vsync", &p), 7);
    CHECK(strcmp(small, "vsync n") == 0);
    CHECK(strcmp(b, "vsync n 5 mean 14766 min 500 max 40000 h 1/0/0/0/2/0/0/0/0/1/0/0/0/1") == 0);
}

TEST(dflip_latency_histogram_and_period)
{
    struct agx_dflip_lat l;

    memset(&l, 0, sizeof l);
    agx_dflip_lat_add(&l, 1500);
    agx_dflip_lat_add(&l, 7000);
    agx_dflip_lat_add(&l, 16999);
    agx_dflip_lat_add(&l, 500000);
    CHECK_EQ(l.n, 4);
    CHECK_EQ(l.min_us, 1500);
    CHECK_EQ(l.max_us, 500000);
    CHECK_EQ(l.hist[0], 1);
    CHECK_EQ(l.hist[2], 1); /* 4..8 ms */
    CHECK_EQ(l.hist[4], 1); /* 16..33 ms */
    CHECK_EQ(l.hist[7], 1);
    CHECK_EQ(l.sum_us, 525499ull);
    CHECK_EQ(agx_dflip_period_100ns(60), 166667);
    CHECK_EQ(agx_dflip_period_100ns(120), 83333);
    CHECK_EQ(agx_dflip_period_100ns(0), 0);
}

TEST(dflip_checkerboard_is_bgrx_cells_and_keeps_the_padding)
{
    enum { w = 130, h = 70, pitch = 576 };
    uint8_t *fb = malloc((size_t)pitch * h);
    uint32_t px;

    memset(fb, 0xab, (size_t)pitch * h);
    CHECK_EQ(agx_dflip_checker(fb, pitch, w, h, 64), AGX_OK);
    memcpy(&px, fb, 4);
    CHECK_EQ(px, 0x00ffffffu); /* cell (0,0) white */
    memcpy(&px, fb + 64 * 4, 4);
    CHECK_EQ(px, 0); /* cell (1,0) black */
    memcpy(&px, fb + (size_t)64 * pitch, 4);
    CHECK_EQ(px, 0); /* cell (0,1) black */
    memcpy(&px, fb + (size_t)64 * pitch + 64 * 4, 4);
    CHECK_EQ(px, 0x00ffffffu);
    CHECK_EQ(fb[w * 4], 0xab); /* the padding */
    CHECK_EQ(agx_dflip_checker(fb, w * 4 - 4, w, h, 64), AGX_EINVAL);
    CHECK_EQ(agx_dflip_checker(fb, pitch, w, h, 0), AGX_EINVAL);
    CHECK_EQ(agx_dflip_checker(NULL, pitch, w, h, 64), AGX_EINVAL);
    free(fb);
}

/* 072 (DISPLAY.md 10.11): the 071 hardware froze after flip 3 with no crumb after it. A stalled interrupt must not hold the present: this simulates the worker against a
 * service whose flip SPI never comes, with STATUS polls as the only way to see a flip finish. Time in us; the frame budget at 120 Hz is 16666 us. */
struct sim {
    uint32_t sub, done; /* the service */
    uint64_t finish_at; /* when the flip in flight finishes (0 = never) */
    uint32_t polls;
};

static void sim_poll(struct sim *s, uint64_t now, uint32_t *seen_done)
{
    s->polls++;
    if (s->finish_at && now >= s->finish_at && s->done != s->sub)
        s->done = s->sub;
    *seen_done = s->done; /* the guest learns only from STATUS, never from an interrupt here */
}

/* the worker's wait for one frame, 1 ms polls (agxdod_frame_wait); returns the verdict and the time it took */
static enum agx_dflip_wait sim_frame(struct sim *s, uint64_t *now, uint32_t want, uint64_t show, uint32_t budget, uint32_t *seen)
{
    uint64_t t0 = *now;
    enum agx_dflip_wait w;

    for (;;) {
        sim_poll(s, *now, seen);
        w = agx_dflip_wait_judge(want, *seen, 0, *now, show, t0, budget, 1);
        if (w != AGX_DFLIP_WAIT_MORE)
            return w;
        *now += 1000;
    }
}

TEST(dflip_stalled_interrupt_never_holds_the_present)
{
    struct sim s = {0, 0, 0, 0};
    uint64_t now = 1000000, show, t0;
    uint32_t budget = agx_dflip_budget_us(120), seen = 0, want;
    enum agx_dflip_wait w;
    unsigned frame, late = 0;

    CHECK_EQ(budget, 16666);
    CHECK_EQ(agx_dflip_budget_us(60), 33333);
    CHECK_EQ(agx_dflip_budget_us(0), 33333);
    CHECK_EQ(agx_dflip_budget_us(24), 34000); /* never above 34 ms */
    /* flip 1 posted at t, it finishes 9 ms later (the G1 latency), no SPI: the next frame sees it by a poll and is READY */
    want = ++s.sub;
    show = now;
    s.finish_at = now + 9000;
    now += 8333;
    w = sim_frame(&s, &now, want, show, budget, &seen);
    CHECK_EQ(w, AGX_DFLIP_WAIT_READY);
    CHECK(now - show >= 9000 && now - show <= 10000);
    /* flip 2 never finishes and nothing interrupts: every later frame completes within the budget (LATE), and at 500 ms the flip is a stall */
    want = ++s.sub;
    show = now;
    s.finish_at = 0;
    for (frame = 0; frame < 100; frame++) {
        now += 8333;
        t0 = now;
        w = sim_frame(&s, &now, want, show, budget, &seen);
        CHECK(now - t0 <= budget + 1000u); /* never pending past the budget: well under dxgkrnl's present wait and the 50 ms target */
        if (w == AGX_DFLIP_WAIT_STALL)
            break;
        CHECK_EQ(w, AGX_DFLIP_WAIT_LATE);
        late++;
    }
    CHECK_EQ(w, AGX_DFLIP_WAIT_STALL);
    CHECK(now - show >= AGX_DFLIP_STALL_US && now - show < AGX_DFLIP_STALL_US + budget + 9334u);
    CHECK(late >= 15 && late <= 25);
    /* the boot framebuffer's flip is never LATE (it has no buffer of ours): only the stall ends the wait */
    CHECK_EQ(agx_dflip_wait_judge(5, 4, 0, 100000, 0, 0, budget, 0), AGX_DFLIP_WAIT_MORE);
    CHECK_EQ(agx_dflip_wait_judge(5, 4, 0, 500000, 0, 0, budget, 0), AGX_DFLIP_WAIT_STALL);
    /* a dead service or a refused flip end the wait at once; FAIL only once the flip is done */
    CHECK_EQ(agx_dflip_wait_judge(5, 4, AGX_DFLIP_EV_DEAD, 10, 0, 0, budget, 1), AGX_DFLIP_WAIT_DEAD);
    CHECK_EQ(agx_dflip_wait_judge(5, 5, AGX_DFLIP_EV_FAIL, 10, 0, 0, budget, 1), AGX_DFLIP_WAIT_FAIL);
    CHECK_EQ(agx_dflip_wait_judge(5, 4, AGX_DFLIP_EV_FAIL, 10, 0, 0, budget, 1), AGX_DFLIP_WAIT_MORE);
    /* nothing posted yet (want 0) and a wrapped counter are READY */
    CHECK_EQ(agx_dflip_wait_judge(0, 0, 0, 0, 0, 0, budget, 1), AGX_DFLIP_WAIT_READY);
    CHECK_EQ(agx_dflip_wait_judge(2u, 0xfffffffeu, 0, 10, 0, 0, budget, 1), AGX_DFLIP_WAIT_MORE);
    CHECK(agx_dflip_seq_ge(1u, 0xffffffffu));
    CHECK(!agx_dflip_seq_ge(0xffffffffu, 1u));
}

TEST(dflip_copy_target_and_health_rate)
{
    CHECK_EQ(agx_dflip_copy_slot(0), 0);
    CHECK_EQ(agx_dflip_copy_slot(1), 1);
    CHECK_EQ(agx_dflip_copy_slot(AGX_DFLIP_SLOT_BOOT), AGX_DFLIP_SLOT_BOOT);
    CHECK_EQ(agx_dflip_copy_slot(7), AGX_DFLIP_SLOT_BOOT);
    CHECK(agx_dflip_health_due(5000, 0, 0, 1));          /* the first line */
    CHECK(!agx_dflip_health_due(5000, 0, 0, 0));         /* nothing changed */
    CHECK(!agx_dflip_health_due(1500000, 0, 1000000, 1)); /* 1 s apart in the first 20 s */
    CHECK(agx_dflip_health_due(2000000, 0, 1000000, 1));
    CHECK(!agx_dflip_health_due(25000000, 0, 21000000, 1)); /* 10 s after that */
    CHECK(agx_dflip_health_due(31000000, 0, 21000000, 1));
    CHECK(strcmp(agx_dflip_wait_name(AGX_DFLIP_WAIT_STALL), "flips stalled (a flip in flight for 500 ms)") == 0);
}

/* ---- 077 (DISPLAY.md 10.16): one flip at the display at a time ---- */

TEST(dflip_gate_hold_and_decode_helpers)
{
    uint64_t r[6] = {5, 3, 1, 0, 1ull | (4ull << 32), 1};
    struct agx_dflip_status s;

    CHECK_EQ(agx_dflip_gate_us(120, 100), 8333u);
    CHECK_EQ(agx_dflip_gate_us(60, 100), 16667u);
    CHECK_EQ(agx_dflip_gate_us(0, 50), 8333u);
    CHECK_EQ(agx_dflip_gate_us(120, 0), 0u);
    CHECK_EQ(agx_dflip_gate_us(120, 999), agx_dflip_gate_us(120, 300));
    CHECK_EQ(agx_dflip_hold_periods(AGX_DFLIP_HOLD_AUTO, 1, 8333), 0u); /* EL2 latch: done is the displayed time */
    CHECK_EQ(agx_dflip_hold_periods(AGX_DFLIP_HOLD_AUTO, 0, 8333), 1u); /* done at the reply: the panel scans the old front a period more */
    CHECK_EQ(agx_dflip_hold_periods(AGX_DFLIP_HOLD_AUTO, 1, 0), 1u);
    CHECK_EQ(agx_dflip_hold_periods(2, 1, 8333), 2u);
    CHECK_EQ(agx_dflip_gate_left(1000, 0, 8333), 0u);
    CHECK_EQ(agx_dflip_gate_left(1000, 900, 8333), 8233u);
    CHECK_EQ(agx_dflip_gate_left(9233, 900, 8333), 0u);
    CHECK_EQ(agx_dflip_gate_left(5000, 900, 0), 0u);
    agx_dflip_status_decode(r, &s);
    CHECK_EQ(s.shown, 1u);
    CHECK_EQ(s.committed, 4u);
}

/* The present path of agx_dod.c as the pure calls it makes (agxdod_frame, agxdod_ptr_frame, agxdod_post, agxdod_ring_sync), against a FIFO DCP that queues every commit
 * and latches the oldest at each vblank (the panel at 8340 us, a random phase). Content is one number per buffer: the frame it holds. The panel samples the buffer it
 * scans every 100 us. DWM frames come every 3 ms and a pointer frame at every 8.333 ms tick, far above the refresh. 076 (done at the DCP's reply, no gate): the queue grows, the
 * ring rewrites buffers the queue still names, and the panel shows a frame older than one it showed before. 077 (EL2's latch gate, hold auto): never. */
struct pres_sim {
    uint32_t content[3], q[256], qh, qt, latched_slot, depth_max, back, shown_max, seen, coalesced, posted;
    uint64_t next_vbl, commit_at, done_at, t_done;
    uint32_t seq_want, seq_done, seq_commit;
    _Bool commit_due, done_due;
};

static void pres_run(uint32_t gate_us, _Bool el2_latch, struct pres_sim *s)
{
    struct agx_dflip_ring r;
    uint32_t hold = agx_dflip_hold_us(120, agx_dflip_hold_periods(AGX_DFLIP_HOLD_AUTO, el2_latch, gate_us)), frame = 0;
    uint64_t t;

    memset(s, 0, sizeof *s);
    s->next_vbl = 4111;
    s->latched_slot = 0xffu;
    agx_dflip_ring_init(&r, 3);
    for (t = 0; t < 2000000; t += 100) {
        _Bool dwm = t % 3000 == 0, ptr = t % 8333 < 100;
        /* the DCP */
        if (s->commit_due && t >= s->commit_at) {
            s->commit_due = 0;
            s->seq_commit = s->seq_want;
            s->q[s->qt++ % 256] = r.inflight;
            if (s->qt - s->qh > s->depth_max)
                s->depth_max = s->qt - s->qh;
            s->done_due = 1;
            s->done_at = t + (el2_latch ? gate_us : 0);
        }
        if (s->done_due && t >= s->done_at) {
            s->done_due = 0;
            s->seq_done = s->seq_commit;
            s->t_done = t;
        }
        while (s->next_vbl <= t) {
            if (s->qt != s->qh)
                s->latched_slot = s->q[s->qh++ % 256];
            s->next_vbl += 8340;
        }
        if (s->latched_slot < 3) {
            uint32_t c = s->content[s->latched_slot];

            if (c < s->shown_max)
                s->back++; /* an older frame on the panel after a newer one: the replay */
            else
                s->shown_max = c;
        }
        /* the KMD: ring_sync, a frame into the pick (DWM's or a pointer frame), then the post */
        if (r.inflight != AGX_DFLIP_NONE && s->seq_done == s->seq_want)
            agx_dflip_ring_done(&r, s->t_done, hold);
        if (dwm || ptr) {
            uint8_t k = agx_dflip_ring_pick(&r);

            if (k < 3 && r.free_us[k] <= t) {
                if (k == r.pending)
                    s->coalesced++;
                s->content[k] = ++frame;
                agx_dflip_ring_written(&r, k, NULL, 0, 1);
            }
        }
        if (r.pending < 3 && s->seq_done == s->seq_want && !s->commit_due && !s->done_due &&
            agx_dflip_gate_left(t, s->t_done, el2_latch ? 0u : gate_us) == 0) {
            agx_dflip_ring_posted(&r, r.pending);
            s->seq_want++;
            s->posted++;
            s->commit_due = 1;
            s->commit_at = t + 700; /* the DCP's reply to swap_end (073: 0.4-1 ms) */
        }
    }
}

TEST(dflip_swaps_faster_than_vblank_never_show_an_older_frame)
{
    struct pres_sim s;

    pres_run(0, 0, &s); /* 076: done at the reply */
    CHECK(s.depth_max > 4);
    CHECK(s.back > 0);
    pres_run(8333, 1, &s); /* 077 on a CAP_LATCH image */
    CHECK(s.depth_max <= 1);
    CHECK_EQ(s.back, 0u);
    CHECK(s.coalesced > 100); /* the frames that came meanwhile replaced the pending one */
    CHECK(s.posted >= 200 && s.posted <= 240); /* 2 s at one period plus the reply each */
    pres_run(8333, 0, &s); /* 077 KMD on the 073 image: the worker's own gate */
    CHECK(s.depth_max <= 1);
    CHECK_EQ(s.back, 0u);
}

/* 078 (DISPLAY.md 10.17): the shadow's rectangles go to every slot, the pending one included; a list too long or "everything" makes every slot stale; invalidate forgets the pointer */
TEST(dflip_ring_damage_reaches_every_slot)
{
    struct agx_dflip_ring r;
    struct agx_fb_rect rc[2] = {R(1, 1, 3, 3), R(5, 5, 6, 6)}, many[AGX_DFLIP_DMG];
    uint32_t i;

    agx_dflip_ring_init(&r, 3);
    for (i = 0; i < 3; i++)
        agx_dflip_ring_written(&r, (uint8_t)i, NULL, 0, 0);
    CHECK_EQ(r.pending, 2);
    agx_dflip_ring_damage(&r, rc, 2, 0);
    for (i = 0; i < 3; i++) {
        CHECK_EQ(r.stale[i], 0);
        CHECK_EQ(r.nd[i], 2);
        CHECK_EQ(r.dmg[i][1].left, 5);
    }
    for (i = 0; i < AGX_DFLIP_DMG; i++)
        many[i] = R(0, 0, 1, 1);
    agx_dflip_ring_damage(&r, many, AGX_DFLIP_DMG, 0); /* 2 + 64 > 64 */
    for (i = 0; i < 3; i++)
        CHECK_EQ(r.stale[i], 1);
    agx_dflip_ring_written(&r, 0, NULL, 0, 0);
    agx_dflip_ring_damage(&r, NULL, 0, 1);
    CHECK_EQ(r.stale[0], 1);
    r.ptr[1] = R(2, 2, 4, 4);
    agx_dflip_ring_invalidate(&r);
    CHECK_EQ(r.ptr[1].right, 0);
}

/* 080 (DISPLAY.md 10.19): DisplayFlipCache values and the byte range a cached buffer is cleaned over (whole rows, clipped to the surface) */
TEST(dflip_cache_modes_and_rows_span)
{
    struct agx_fb_rect a = R(10, 3, 20, 7), out = R(0, -5, 4, 2), below = R(0, 50, 4, 60), empty = R(5, 5, 5, 9);
    uint64_t off = 1, len = 1;

    CHECK_EQ(agx_dflip_cache_mode(0), AGX_DFLIP_CACHE_WC);
    CHECK_EQ(agx_dflip_cache_mode(1), AGX_DFLIP_CACHE_CLEAN);
    CHECK_EQ(agx_dflip_cache_mode(2), AGX_DFLIP_CACHE_OLD);
    CHECK_EQ(agx_dflip_cache_mode(7), AGX_DFLIP_CACHE_WC);
    CHECK(agx_dflip_rows_span(&a, 256, 40, &off, &len));
    CHECK_EQ(off, 3u * 256u);
    CHECK_EQ(len, 4u * 256u);
    CHECK(agx_dflip_rows_span(&out, 256, 40, &off, &len)); /* clipped at the top */
    CHECK_EQ(off, 0u);
    CHECK_EQ(len, 2u * 256u);
    CHECK(!agx_dflip_rows_span(&below, 256, 40, &off, &len));
    CHECK_EQ(len, 0u);
    CHECK(!agx_dflip_rows_span(&empty, 256, 40, &off, &len));
    CHECK(!agx_dflip_rows_span(NULL, 256, 40, &off, &len));
}

/* 079 (DISPLAY.md 10.18): the grid cadence gate, the phase on the grid and the drift (the beat) of a series of flips against it */
TEST(dflip_grid_gate_phase_and_drift)
{
    struct agx_dflip_drift d;
    int64_t t;
    uint32_t i;

    CHECK_EQ(agx_dflip_grid_gate_us(120, 1500), 8333 - 1500);
    CHECK_EQ(agx_dflip_grid_gate_us(0, 1500), 16667 - 1500);  /* 60 Hz: the same margin */
    CHECK_EQ(agx_dflip_grid_gate_us(60, 1500), 16667 - 1500);
    CHECK_EQ(agx_dflip_grid_gate_us(120, 9000), 8333 - 4166); /* never below half a period */
    CHECK_EQ(agx_dflip_grid_phase_ns(0, 120), 0);
    CHECK_EQ(agx_dflip_grid_phase_ns(8333333, 120), 8333333);
    CHECK_EQ(agx_dflip_grid_phase_ns(8333334, 120), 0);
    CHECK_EQ(agx_dflip_grid_phase_ns(-1000, 120), 8333333 - 1000); /* a time before tick 0 lies late in the period before */
    CHECK_EQ(agx_dflip_grid_phase_ns(1000000000ll * 3600 + 700000, 120), 700000); /* no drift of the grid itself over an hour */
    CHECK_EQ(agx_dflip_ticks_ns(24000, 24000000), 1000000);
    CHECK_EQ(agx_dflip_ticks_ns(-24, 24000000), -1000);
    /* locked: every flip 600-900 us after its tick, 5 s: drift ~0, no wraps */
    memset(&d, 0, sizeof d);
    for (i = 0; i < 600; i++)
        agx_dflip_drift_add(&d, (int64_t)i * 1000000000ll / 120 + 600000 + (i % 4) * 100000, 120);
    CHECK_EQ(d.wraps, 0);
    CHECK(agx_dflip_drift_ns_per_s(&d) > -2000 && agx_dflip_drift_ns_per_s(&d) < 2000);
    CHECK(d.ph_min >= 599999 && d.ph_min <= 600000); /* the test grid rounds down by up to 1 ns */
    /* 077's pace: one flip each period + 1 ms: the phase moves 1 ms per flip, about 110 periods a second -> a beat of ~13 Hz against the grid */
    memset(&d, 0, sizeof d);
    for (i = 0, t = 0; i < 550; i++, t += 9333333)
        agx_dflip_drift_add(&d, t, 120);
    CHECK(d.wraps > 50);
    CHECK(agx_dflip_drift_ns_per_s(&d) > 107000000ll && agx_dflip_drift_ns_per_s(&d) < 108000000ll); /* 1 ms per 9.333 ms */
    /* a panel-like clock 100 ppm off: 0.1 ms per s, no wrap in 5 s */
    memset(&d, 0, sizeof d);
    for (i = 0; i < 600; i++)
        agx_dflip_drift_add(&d, (int64_t)i * 8333333 + (int64_t)i * 833 + 4000000, 120);
    CHECK_EQ(d.wraps, 0);
    CHECK(agx_dflip_drift_ns_per_s(&d) > 95000 && agx_dflip_drift_ns_per_s(&d) < 105000);
}

/* ---- 083 (DISPLAY.md 10.20): DWM presenting at every vsync ------------------------------------------------------------------------------------------------------------------
 * A time-stepped model (10 us) of testufo on the desktop at 120 Hz, from dxgkrnl's BLTQUEUE to the panel:
 *  - the tick grid at 8333.3 us, each tick 0-500 us late; the vsync goes to dxgkrnl at the tick;
 *  - DWM always has a frame ready; BLTQUEUE calls PresentDisplayOnly at the first vsync after the previous present's progress (DISPLAY.md 10.15 section 3), 100-400 us late;
 *  - the KMD: a present copies its rectangles into the shadow (300-1100 us), a flip buffer build copies 200-900 us;
 *  - EL2: the DCP replies 400-1000 us after the SHOW; "done" is the DCP's gone 3.5-7.3 ms after the reply (one swap in 50 up to 8.9 ms: p79b) or the timer gate 6833 us
 *    after the submit; the KMD sees it 50-300 us later;
 *  - the ring with the scan hold the KMD uses, one flip at the display, the latch at the tick.
 * rule083: the present completes at its shadow copy, builds take only a writable buffer, the post is a step. rule079: one thread that picks a buffer, sleeps out its hold,
 * copies, completes, then sleeps for the next tick and for the flip before (agxdod_frame / agxdod_post of 079). */
struct pace_sim {
    uint32_t presents, flips, near1, near2, other, maxwait_us, maxp2prog_us;
};

static uint32_t sim_rand(uint32_t *s, uint32_t lo, uint32_t hi)
{
    *s = *s * 1103515245u + 12345u;
    return lo + (uint32_t)((*s >> 8) % (hi - lo + 1u));
}

static void pace_run(_Bool rule083, _Bool gone, uint32_t hold_us, uint32_t nbuf, struct pace_sim *o)
{
    enum { T_END = 5500000, T_WARM = 500000, STEP = 10 };
    struct agx_dflip_ring r;
    uint32_t seed = 777u + (gone ? 1u : 0u) + hold_us + nbuf * 7u, tick_n = 0, pend_tick = 0, k = 1;
    uint64_t t, next_tick = 8333, ddi_at = 0, busy_until = 0, done_seen = 0, last_ddi = 0, job_t = 0, frame_t = 0;
    _Bool job = 0, present_out = 0, frame_due = 0, inflight = 0, vsync_now = 0;
    int phase = 0; /* rule079: 0 idle, 1 hold, 2 copy, 3 latch, 4 flip wait */
    uint8_t s79 = AGX_DFLIP_NONE;
    uint32_t n0 = 0;

    memset(o, 0, sizeof *o);
    agx_dflip_ring_init(&r, nbuf);
    for (t = 0; t < T_END; t += STEP) {
        vsync_now = 0;
        if (t >= next_tick) {
            tick_n++;
            vsync_now = 1;
            k++;
            next_tick = (uint64_t)k * 1000000u / 120u + sim_rand(&seed, 0, 500);
        }
        /* BLTQUEUE: the next present at a vsync after the previous one's progress */
        if (vsync_now && !present_out && !ddi_at)
            ddi_at = t + sim_rand(&seed, 100, 400);
        if (ddi_at && t >= ddi_at) {
            ddi_at = 0;
            present_out = 1;
            job = 1;
            job_t = t;
            if (t >= T_WARM) {
                uint64_t d = last_ddi ? t - last_ddi : 0;

                o->presents++;
                if (last_ddi && d >= 7300 && d < 9400)
                    o->near1++;
                else if (last_ddi && d >= 15600 && d < 17800)
                    o->near2++;
                else if (last_ddi)
                    o->other++;
            }
            last_ddi = t;
        }
        /* the flip seen done */
        if (inflight && done_seen && t >= done_seen) {
            agx_dflip_ring_done(&r, t, hold_us);
            inflight = 0;
            done_seen = 0;
        }
        if (t < busy_until)
            continue;
        if (rule083) {
            if (phase == 2) { /* a copy just ended */
                phase = 0;
                if (n0 == 1) { /* the present's shadow copy: the progress */
                    present_out = 0;
                    frame_due = 1;
                    if (t >= T_WARM) {
                        if (t - job_t > o->maxp2prog_us)
                            o->maxp2prog_us = (uint32_t)(t - job_t);
                    }
                } else { /* a build */
                    if (r.pending >= r.nbuf)
                        pend_tick = tick_n;
                    agx_dflip_ring_written(&r, s79, NULL, 0, 0);
                }
            }
            if (job) {
                job = 0;
                if (t >= T_WARM && t - job_t > o->maxwait_us)
                    o->maxwait_us = (uint32_t)(t - job_t); /* the present waited for the worker */
                n0 = 1;
                phase = 2;
                busy_until = t + sim_rand(&seed, 300, 1100);
                continue;
            }
            if (frame_due) {
                uint64_t fa;
                uint8_t s = agx_dflip_ring_pick_now(&r, t, &fa);

                if (s < r.nbuf) {
                    frame_due = 0;
                    s79 = s;
                    n0 = 2;
                    phase = 2;
                    busy_until = t + sim_rand(&seed, 200, 900);
                    continue;
                }
            }
            if (agx_dflip_post_rule(r.pending < r.nbuf, 1, tick_n, pend_tick, inflight) == AGX_DFLIP_POST_NOW) {
                uint64_t reply = t + sim_rand(&seed, 400, 1000);
                uint64_t done = gone ? reply + (sim_rand(&seed, 0, 49) == 0 ? sim_rand(&seed, 7300, 8900) : sim_rand(&seed, 3500, 7300)) : t + 6833;

                if (done < reply)
                    done = reply;
                agx_dflip_ring_posted(&r, r.pending);
                inflight = 1;
                done_seen = done + sim_rand(&seed, 50, 300);
                if (t >= T_WARM)
                    o->flips++;
            }
        } else {
            switch (phase) {
            case 0:
                if (!job)
                    break;
                job = 0;
                if (t >= T_WARM && frame_t)
                    (void)frame_t;
                s79 = agx_dflip_ring_pick(&r);
                if (s79 >= r.nbuf) { /* two buffers: wait for the flip (not modelled with 3) */
                    job = 1;
                    break;
                }
                phase = 1;
                /* fallthrough */
            case 1:
                if (s79 != r.pending && r.free_us[s79] > t)
                    break; /* the hold sleep */
                phase = 2;
                busy_until = t + sim_rand(&seed, 300, 1100) + sim_rand(&seed, 200, 900); /* shadow copy + build */
                break;
            case 2: /* the copy ended: the progress, then the post sleeps for the next tick */
                if (r.pending >= r.nbuf)
                    pend_tick = tick_n;
                agx_dflip_ring_written(&r, s79, NULL, 0, 0);
                present_out = 0;
                if (t >= T_WARM && t - job_t > o->maxp2prog_us)
                    o->maxp2prog_us = (uint32_t)(t - job_t);
                if (t >= T_WARM && t - job_t > o->maxwait_us)
                    o->maxwait_us = (uint32_t)(t - job_t);
                phase = 3;
                break;
            case 3:
                if (tick_n == pend_tick)
                    break;
                phase = 4;
                /* fallthrough */
            case 4:
                if (inflight)
                    break;
                {
                    uint64_t reply = t + sim_rand(&seed, 400, 1000);
                    uint64_t done = gone ? reply + (sim_rand(&seed, 0, 49) == 0 ? sim_rand(&seed, 7300, 8900) : sim_rand(&seed, 3500, 7300)) : t + 6833;

                    if (done < reply)
                        done = reply;
                    agx_dflip_ring_posted(&r, r.pending);
                    inflight = 1;
                    done_seen = done + sim_rand(&seed, 50, 300);
                    if (t >= T_WARM)
                        o->flips++;
                }
                phase = 0;
                break;
            }
        }
    }
}

TEST(dflip_083_dwm_at_every_vsync_gets_120_presents_and_120_flips)
{
    struct pace_sim o;
    uint32_t hold_gone = agx_dflip_hold_grid_us(120, 1, 1500), hold_timer = agx_dflip_hold_grid_us(120, 0, 1500), hold_079 = agx_dflip_hold_us(120, 1);

    CHECK_EQ(hold_gone, 500u);
    CHECK_EQ(hold_timer, 3000u);
    CHECK_EQ(agx_dflip_hold_grid_us(120, 0, 9000), 8833u); /* never above one period + 500 us */
    CHECK_EQ(hold_079, 8833u);
    /* 083, the gone gate (the config on the M5) and the timer gate: 120 presents and 120 flips per s, one cadence, and no present waits 1 ms for anything */
    pace_run(1, 1, hold_gone, 3, &o);
    printf("  083 gone : presents %u flips %u (5 s), intervals 8.3 ms %u, 16.7 ms %u, other %u, max wait %u us, max p2prog %u us\n", o.presents, o.flips, o.near1, o.near2, o.other,
           o.maxwait_us, o.maxp2prog_us);
    CHECK(o.presents >= 595 && o.flips >= 590);
    CHECK(o.near2 == 0 && o.near1 + 2u >= o.presents);
    CHECK(o.maxwait_us <= 1000u && o.maxp2prog_us <= 2100u);
    pace_run(1, 0, hold_timer, 3, &o);
    printf("  083 timer: presents %u flips %u, intervals 8.3 ms %u, 16.7 ms %u, other %u, max wait %u us, max p2prog %u us\n", o.presents, o.flips, o.near1, o.near2, o.other,
           o.maxwait_us, o.maxp2prog_us);
    CHECK(o.presents >= 595 && o.flips >= 590);
    CHECK(o.near2 == 0 && o.maxwait_us <= 1000u);
    /* 083's present path with 079's one-period hold: presents stay at 120, the flips lose ticks (the hold, not the present, is then the limit) */
    pace_run(1, 0, hold_079, 3, &o);
    printf("  083 timer, 079 hold: presents %u flips %u, max wait %u us\n", o.presents, o.flips, o.maxwait_us);
    CHECK(o.presents >= 595 && o.flips < 560);
    /* the 079 worker on the same model */
    /* the 079 worker on the same model: the hardware's bimodal cadence (p79 testufo: 388 presents in 5 s, 176 near 8.3 ms, 190 near 16.7 ms) */
    pace_run(0, 1, hold_079, 3, &o);
    printf("  079 gone : presents %u flips %u, intervals 8.3 ms %u, 16.7 ms %u, other %u, max p2prog %u us\n", o.presents, o.flips, o.near1, o.near2, o.other, o.maxp2prog_us);
    CHECK(o.presents < 540 && o.near2 > 60 && o.maxp2prog_us > 8333u);
    pace_run(0, 0, hold_079, 3, &o);
    printf("  079 timer: presents %u flips %u, intervals 8.3 ms %u, 16.7 ms %u, other %u, max p2prog %u us\n", o.presents, o.flips, o.near1, o.near2, o.other, o.maxp2prog_us);
    CHECK(o.presents < 480 && o.near2 > 120);
}

/* 083: pick_now never hands out a held buffer, the post rule's order (pending, the tick, the flip before) */
TEST(dflip_083_pick_now_and_post_rule)
{
    struct agx_dflip_ring r;
    uint64_t fa = 0;
    uint8_t s;

    agx_dflip_ring_init(&r, 3);
    s = agx_dflip_ring_pick_now(&r, 0, &fa);
    CHECK(s < 3);
    agx_dflip_ring_written(&r, s, NULL, 0, 1);
    CHECK_EQ(agx_dflip_ring_pick_now(&r, 0, &fa), s); /* the pending slot is always writable */
    agx_dflip_ring_posted(&r, s);
    agx_dflip_ring_done(&r, 1000, 500); /* the boot framebuffer was the front: nothing held */
    s = agx_dflip_ring_pick_now(&r, 1000, &fa);
    CHECK(s < 3 && s != r.front);
    agx_dflip_ring_written(&r, s, NULL, 0, 1);
    agx_dflip_ring_posted(&r, s);
    agx_dflip_ring_done(&r, 9000, 3000); /* the old front is held until 12000 */
    s = agx_dflip_ring_pick(&r);
    CHECK(s < 3);
    CHECK_EQ(agx_dflip_ring_pick_now(&r, 9500, &fa), s); /* the third slot was never held */
    agx_dflip_ring_written(&r, s, NULL, 0, 1);
    agx_dflip_ring_posted(&r, s);
    agx_dflip_ring_done(&r, 10000, 3000);
    /* now both non-front slots are held: until 12000 and 13000 */
    CHECK_EQ(agx_dflip_ring_pick_now(&r, 11000, &fa), AGX_DFLIP_NONE);
    CHECK_EQ(fa, 12000u);
    CHECK(agx_dflip_ring_pick_now(&r, 12000, &fa) < 3);
    agx_dflip_ring_init(&r, 2);
    agx_dflip_ring_written(&r, 0, NULL, 0, 1);
    agx_dflip_ring_posted(&r, 0);
    agx_dflip_ring_done(&r, 0, 0);
    agx_dflip_ring_written(&r, 1, NULL, 0, 1);
    agx_dflip_ring_posted(&r, 1);
    CHECK_EQ(agx_dflip_ring_pick_now(&r, 99999, &fa), AGX_DFLIP_NONE); /* two buffers, a flip in flight */
    CHECK_EQ(fa, UINT64_MAX);
    CHECK_EQ(agx_dflip_post_rule(0, 1, 5, 4, 0), AGX_DFLIP_POST_IDLE);
    CHECK_EQ(agx_dflip_post_rule(1, 1, 4, 4, 0), AGX_DFLIP_POST_TICK);
    CHECK_EQ(agx_dflip_post_rule(1, 1, 5, 4, 1), AGX_DFLIP_POST_FLIP);
    CHECK_EQ(agx_dflip_post_rule(1, 1, 5, 4, 0), AGX_DFLIP_POST_NOW);
    CHECK_EQ(agx_dflip_post_rule(1, 0, 4, 4, 0), AGX_DFLIP_POST_NOW); /* no latch: at once */
}

/* ---- W3 (v2): displays 1..4, MODES, SET_MODE, DISPLAY_EV ---- */

TEST(dflip_v2_x1_carries_the_display_and_display_0_is_v1_unchanged)
{
    uint32_t op;

    for (op = 0; op <= AGX_DFLIP_OP_TIMES; op++)
        CHECK_EQ(agx_dflip_x1(op, 0), op); /* display 0: x1 is the bare op, as before */
    CHECK_EQ(agx_dflip_x1(AGX_DFLIP_OP_PROBE, 1), 0x10000u);
    CHECK_EQ(agx_dflip_x1(AGX_DFLIP_OP_SHOW, 4), 0x40003u);
    CHECK_EQ(agx_dflip_x1(AGX_DFLIP_OP_SET_MODE, 2), 0x2000du);
    CHECK_EQ(agx_dflip_x1(0x1ffffu, 0x1ffu), 0xffffffu); /* op masked to 16 bits, display to 8 */
    CHECK_EQ(agx_dflip_x1_op(0x2000du), 13);
    CHECK_EQ(agx_dflip_x1_display(0x2000du), 2);
    /* the v1 encoders are untouched */
    uint64_t a[5];
    agx_dflip_show_args(AGX_DFLIP_SLOT_BOOT, W, H, 0, a);
    CHECK_EQ(a[0], 0xff);
    CHECK_EQ(a[1], (uint64_t)W | ((uint64_t)H << 16) | (2ull << 32));
    CHECK_EQ(a[2], 0);
    agx_dflip_map_args(3, 0x10b00000000ull, 0x1d80000, a);
    CHECK_EQ(a[0], 3);
    CHECK_EQ(a[1], 0x10b00000000ull);
    CHECK_EQ(a[2], 0x1d80000);
    CHECK_STR(agx_dflip_err_name(AGX_DFLIP_E_DART), "IOMMU map failed");
    CHECK_STR(agx_dflip_err_name(0), "ok");
}

TEST(dflip_v2_numbers_are_the_el2_headers)
{
    /* check_dflip_abi.sh compares every number with openboot/src/dcpx/dcpx_svc_core.h; these pin the values the plan names */
    CHECK_EQ(AGX_DFLIP_CAP_DISPLAYS, 0x400);
    CHECK_EQ(AGX_DFLIP_OP_MODES, 12);
    CHECK_EQ(AGX_DFLIP_OP_SET_MODE, 13);
    CHECK_EQ(AGX_DFLIP_OP_DISPLAY_EV, 14);
    CHECK_EQ(AGX_DFLIP_HOME_SLOT, 7);
    CHECK_EQ(AGX_DFLIP_E_NO_PIPE, -7);
    CHECK_EQ(AGX_DFLIP_XP_FLIP, 0x20);
    CHECK_EQ(AGX_DFLIP_XP_HOME, 0x40);
    CHECK(strstr(agx_dflip_err_name(AGX_DFLIP_E_NO_PIPE), "external") != NULL);
}

TEST(dflip_v2_probe_of_a_display_decodes_every_field)
{
    struct agx_dflip_probe p0;
    struct agx_dflip_xprobe x;
    uint64_t r[6] = {0};

    /* PROBE(0) with CAP_DISPLAYS */
    probe_regs(r, AGX_DFLIP_CAP_SHOW | AGX_DFLIP_CAP_LATCH | AGX_DFLIP_CAP_DISPLAYS, 1);
    CHECK_EQ(agx_dflip_probe_parse(0, r, W, H, &p0, NULL), AGX_OK);
    CHECK(agx_dflip_probe_has_displays(&p0));
    probe_regs(r, AGX_DFLIP_CAP_SHOW, 1);
    CHECK_EQ(agx_dflip_probe_parse(0, r, W, H, &p0, NULL), AGX_OK);
    CHECK(!agx_dflip_probe_has_displays(&p0));
    CHECK(!agx_dflip_probe_has_displays(NULL));

    /* a LINKED, mode SET, home mapped display at 1920x1080@60: the shape EL2 answers (dcpx_svc_ext + the link stage) */
    memset(r, 0, sizeof r);
    r[0] = 0x1 | 0x2 | 0x4 | 0x10 | 0x20 | 0x40 | ((uint64_t)AGX_DFLIP_LK_LINKED << 8);
    r[1] = AGX_DFLIP_XS_MODESET | (3ull << 8) | (0ull << 16) | (2ull << 24) | (60ull << 32);
    r[2] = 1920ull | (1080ull << 32);
    r[3] = AGX_DFLIP_MM_SET | (0ull << 8) | (0ull << 16) | (8ull << 24) | (51ull << 32) | (4ull << 48);
    r[4] = 8ull | (7ull << 8) | (2ull << 32);
    CHECK_EQ(agx_dflip_xprobe_decode(0, r, &x), AGX_OK);
    CHECK(x.attached && x.linked && x.modeset && !x.dead && x.bound && x.flip && x.home);
    CHECK_EQ(x.link_stage, AGX_DFLIP_LK_LINKED);
    CHECK_EQ(x.state, AGX_DFLIP_XS_MODESET);
    CHECK_EQ(x.step, 3);
    CHECK_EQ(x.sess, 0);
    CHECK_EQ(x.pipes, 2);
    CHECK_EQ(x.hz, 60);
    CHECK_EQ(x.w, 1920);
    CHECK_EQ(x.h, 1080);
    CHECK_EQ(x.mm_stage, AGX_DFLIP_MM_SET);
    CHECK_EQ(x.mm_picked, 8);
    CHECK_EQ(x.n_timings, 51);
    CHECK_EQ(x.n_colors, 4);
    CHECK_EQ(x.nslots, 8);
    CHECK_EQ(x.home_slot, 7);
    CHECK_EQ(x.mode_gen, 2);

    /* a failed mode machine: rc is a signed byte */
    r[0] = 0x1 | 0x2;
    r[3] = AGX_DFLIP_MM_FAILED | (5ull << 8) | (0xfeull << 16);
    CHECK_EQ(agx_dflip_xprobe_decode(0, r, &x), AGX_OK);
    CHECK(x.linked && !x.modeset && !x.flip && !x.home);
    CHECK_EQ(x.mm_why, 5);
    CHECK_EQ((int)x.mm_rc, -2);

    /* an error answer clears the struct */
    CHECK_EQ(agx_dflip_xprobe_decode(AGX_DFLIP_E_NO_PIPE, r, &x), AGX_EINVAL);
    CHECK(!x.linked && x.w == 0);
    CHECK_EQ(agx_dflip_xprobe_decode(0, NULL, &x), AGX_EINVAL);
    CHECK_EQ(agx_dflip_xprobe_decode(0, r, NULL), AGX_EINVAL);
}

TEST(dflip_v2_modes_set_mode_and_display_ev_encode_and_decode)
{
    uint64_t a[5], r[6] = {0};
    struct agx_dflip_mode_entry e;
    _Bool started = 1, armed = 0;
    uint32_t mask = 0;

    agx_dflip_modes_args(8, a);
    CHECK_EQ(a[0], 8);
    CHECK_EQ(a[1] | a[2] | a[3] | a[4], 0);
    r[0] = 1920ull | (1080ull << 32);
    r[1] = (60ull << 16) | (1ull << 32);
    r[2] = 0x11ull | (0x22ull << 32);
    r[3] = 51;
    CHECK_EQ(agx_dflip_modes_decode(0, r, &e), AGX_OK);
    CHECK_EQ(e.w, 1920);
    CHECK_EQ(e.h, 1080);
    CHECK_EQ(e.hz_q16, 60u << 16);
    CHECK(e.valid);
    CHECK_EQ(e.raw4, 0x11);
    CHECK_EQ(e.raw5, 0x22);
    CHECK_EQ(e.count, 51);
    CHECK_EQ(agx_dflip_modes_decode(AGX_DFLIP_E_INVALID, r, &e), AGX_EINVAL); /* index >= count */
    CHECK_EQ(e.count, 0);
    CHECK_EQ(agx_dflip_modes_decode(AGX_DFLIP_E_NO_PIPE, r, &e), AGX_EINVAL);

    agx_dflip_set_mode_args(1920, 1080, 60, a);
    CHECK_EQ(a[0], 1920ull | (1080ull << 16) | (60ull << 32));
    CHECK_EQ(a[1] | a[2] | a[3] | a[4], 0);
    agx_dflip_set_mode_args(0x12345, 0x23456, 0x34567, a); /* masked to 16 bits each: the reserved bits stay clear */
    CHECK_EQ(a[0] >> 48, 0);
    memset(r, 0, sizeof r);
    CHECK_EQ(agx_dflip_set_mode_decode(0, r, &started), AGX_OK);
    CHECK(!started);
    r[0] = 1;
    CHECK_EQ(agx_dflip_set_mode_decode(0, r, &started), AGX_OK);
    CHECK(started);
    r[0] = 2;
    CHECK_EQ(agx_dflip_set_mode_decode(0, r, &started), AGX_EINVAL);
    r[0] = 1;
    CHECK_EQ(agx_dflip_set_mode_decode(AGX_DFLIP_E_BUSY, r, &started), AGX_EINVAL);

    agx_dflip_ev_args(1, a);
    CHECK_EQ(a[0], 1);
    agx_dflip_ev_args(0, a);
    CHECK_EQ(a[0], 0);
    r[0] = 0x6; /* displays 1 and 2 */
    r[1] = 1;
    CHECK_EQ(agx_dflip_ev_decode(0, r, &mask, &armed), AGX_OK);
    CHECK_EQ(mask, 6);
    CHECK(armed);
    CHECK_EQ(agx_dflip_ev_decode(AGX_DFLIP_E_INVALID, r, &mask, &armed), AGX_EINVAL);
    CHECK_EQ(agx_dflip_ev_decode(0, r, NULL, &armed), AGX_EINVAL);
}
