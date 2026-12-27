// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The flips of the internal panel at 120 Hz on the real dcp_zc.c (dcp_host_zc.c), with a model of its DCP, of the cores' ticks and of the Windows driver around it.
 * Recorded on 2026-12-26 (TestUFO on the panel alone, driver 1.4.556.0, object 58800aaf, 1209 refreshes of the trace, 1203 of the counters): 211 refreshes without a new image behind a flip that missed
 * its boundary; swap done 1 to 5 ms behind the SHOW, or a whole refresh later (9 to 12 ms) for 209 of 985; the SHOW leaves 2.6 to 5.7 ms behind the driver's tick, 3.9 in the middle, and
 * swap done is seen 7.2 ms behind it. */
#include "dbg_test.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dcpx_hostshim.h"
#include "asc.h"
#include "dcp_flip.h"
#include "dcp_host_zc.h"
#undef __asm__
#undef volatile

u64 host_us;
void *adt;
struct aic *aic;
struct boot_args cur_boot_args;
u64 mem_size_actual;
u64 ticks_to_usecs(u64 t) { return t / 24; }
u64 timeout_calculate(u32 us) { return host_us + us; }
bool timeout_expired(u64 end) { return host_us >= end; }
void dc_civac_range(void *a, size_t n) { (void)a; (void)n; }
static bool lock_held; /* flip_lock is held by another vCPU */
bool spin_trylock(spinlock_t *l) { (void)l; return !lock_held; }
void spin_lock(spinlock_t *l) { (void)l; }
void spin_unlock(spinlock_t *l) { (void)l; }
int debug_printf(const char *f, ...) { (void)f; return 0; }
bool iodev_console_trylock(void) { return false; }
void iodev_console_unlock(void) {}
void lifeline_log_write(const void *s, size_t n) { (void)s; (void)n; }
/* the boot's sequence (dcp_zc_run) is linked, never run */
asc_dev_t *asc_init(const char *p) { (void)p; return NULL; }
int adt_path_offset(const void *a, const char *p) { (void)a; (void)p; return -1; }
int adt_path_offset_trace(const void *a, const char *p, int *o) { (void)a; (void)p; (void)o; return -1; }
int adt_first_child_offset(const void *a, int o) { (void)a; (void)o; return -1; }
const void *adt_getprop(const void *a, int o, const char *n, u32 *l) { (void)a; (void)o; (void)n; (void)l; return NULL; }
int adt_getprop_copy(const void *a, int o, const char *n, void *b, size_t l) { (void)a; (void)o; (void)n; (void)b; (void)l; return -1; }
int adt_get_reg(const void *a, int *p, const char *n, int i, u64 *b, u64 *s) { (void)a; (void)p; (void)n; (void)i; (void)b; (void)s; return -1; }
bool adt_is_compatible(const void *a, int o, const char *c) { (void)a; (void)o; (void)c; return false; }
u32 host_rd32(u64 a) { (void)a; return 1; } /* the outbox line is enabled */
static u32 line_vec; /* the DCP's mailbox line, unmasked at the AIC */
void aic_unmask_irq(u32 irq) { line_vec = irq; }

/* ---- the DCP ---- */

#define MAGIC 0x20504f49u
#define RB_SZ 0x1e80u
#define OPQ   64u
static struct {
    struct zc_ring tx, rx; /* as the AP names them */
    u8 txb[0x4000], rxb[0x4000], bltx[0x4000], blrx[0x4000];
    u64 msg[64];
    u32 h, t;
    struct {
        struct dcpx_entry cmd;
        u8 body[0x140];
        u64 t_us;
    } q[OPQ];
    u32 qh, qn;
    u8 ctr;
    /* the panel */
    u32 id, rtt, commits, bright, sets, gets, order; /* order: a swap command out of its order */
    u32 last;
    double period, t0, deadline, gone_at;
} fw;

static u32 r32p(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static void w32p(u8 *p, u32 v) { memcpy(p, &v, 4); }

bool asc_can_recv(asc_dev_t *a) { (void)a; return fw.h != fw.t; }
bool asc_can_send(asc_dev_t *a) { (void)a; return true; }
bool asc_recv(asc_dev_t *a, struct asc_message *m)
{
    (void)a;
    if (fw.h == fw.t)
        return false;
    m->msg0 = fw.msg[fw.h++ % 64];
    m->msg1 = 0x23;
    return true;
}
bool asc_send(asc_dev_t *a, const struct asc_message *m)
{
    struct zc_ring *r = &fw.tx;

    (void)a;
    if (m->msg0 >> 48 != 0xa2)
        return true;
    while (r32p(r->hdr + 0x80) != r32p(r->hdr + 0x100)) {
        u32 rp = r32p(r->hdr + 0x80), n;
        struct dcpx_entry e;

        CHECK_EQ(r32p(r->buf + rp), MAGIC);
        n = r32p(r->buf + rp + 4);
        if (n > RB_SZ - rp - 16)
            rp = 0;
        CHECK_EQ(dcpx_entry_parse(r->buf + rp + 16, n, &e), 0);
        CHECK(fw.qn < OPQ);
        fw.q[(fw.qh + fw.qn) % OPQ].cmd = e;
        memcpy(fw.q[(fw.qh + fw.qn) % OPQ].body, e.body, e.blen < 0x140 ? e.blen : 0x140);
        fw.q[(fw.qh + fw.qn++) % OPQ].t_us = host_us;
        rp = ALIGN_UP(rp + 16 + n, 128);
        w32p(r->hdr + 0x80, rp >= RB_SZ ? 0 : rp);
    }
    return true;
}

static double boundary(double t)
{
    double k = (t - fw.t0) / fw.period, i = (double)(long long)k;

    return fw.t0 + fw.period * (i < k ? i + 1 : i);
}

/* one command at a time, each takes rtt */
static void fw_step(void)
{
    static u64 busy;

    if (busy > host_us + 100000)
        busy = 0;
    while (fw.qn) {
        struct dcpx_entry *c = &fw.q[fw.qh % OPQ].cmd;
        const u8 *b = fw.q[fw.qh % OPQ].body;
        u64 from = fw.q[fw.qh % OPQ].t_us > busy ? fw.q[fw.qh % OPQ].t_us : busy;
        u32 op = r32p(b), n, wp = r32p(fw.rx.hdr + 0x100), at = wp;
        u8 f[0x200];

        if (host_us < from + fw.rtt)
            return;
        busy = host_us;
        fw.qh++;
        fw.qn--;
        if (c->oob)
            memcpy((void *)c->rxbuf, b, 0x10);
        switch (op) {
            case 0xf:
                fw.order += fw.last != 0x12;
                w32p((u8 *)c->rxbuf + 0x14, ++fw.id);
                break;
            case 0x10:
                fw.order += fw.last != 0xf;
                break;
            case 0x12:
                fw.order += fw.last != 0x10;
                fw.gone_at = boundary((double)host_us + fw.deadline);
                fw.commits++;
                break;
            case 0x14:
                fw.bright = r32p(b + 0x14);
                fw.sets++;
                break;
            case 0x13:
                break;
            default: /* the read back */
                w32p((u8 *)c->rxbuf + 0xc, 0x14);
                w32p((u8 *)c->rxbuf + 0x10, fw.bright);
                fw.gets++;
        }
        if (op == 0xf || op == 0x10 || op == 0x12)
            fw.last = op;
        n = c->oob ? dcpx_frame_reply(f, sizeof f, fw.ctr++, c, NULL, 0, c->rxbuf, 0x100) : dcpx_frame_reply(f, sizeof f, fw.ctr++, c, b, 0x10, 0, 0);
        if (op == 0x13 && (double)host_us < fw.gone_at)
            w32p(f + 0x1c, 0xe00002bcu); /* still current or pending */
        if (wp + 16 + n > RB_SZ) {
            w32p(fw.rx.buf + wp, MAGIC);
            w32p(fw.rx.buf + wp + 4, n);
            at = 0;
        }
        w32p(fw.rx.buf + at, MAGIC);
        w32p(fw.rx.buf + at + 4, n);
        memcpy(fw.rx.buf + at + 16, f, n);
        wp = ALIGN_UP(at + 16 + n, 128);
        w32p(fw.rx.hdr + 0x100, wp >= RB_SZ ? 0 : wp);
        CHECK(fw.t - fw.h < 64);
        fw.msg[fw.t++ % 64] = 0x85ull << 48 | (wp >= RB_SZ ? 0 : wp);
    }
}

/* ---- the driver ---- */

static u32 rnd_s;
static u32 rnd(u32 n)
{
    rnd_s = rnd_s * 1103515245u + 12345u;
    return (rnd_s >> 8) % n;
}

static s64 hvc(u32 op, u64 x2, u64 x3, u64 o[6])
{
    u64 a[5] = {x2, x3, 3456 * 4, 0, 0};
    bool raise;

    return dcp_flip_hvc(op, a, o, NULL, &raise);
}

struct flips {
    u32 ticks, missing, shown, held, takes, asked, sets;
    double lat_ms; /* SHOW to swap done, of the flips in time */
};
enum { BY_TICK, BY_IRQ };

/* Ten seconds behind one of warming up. The driver: its tick `at` us in front of the boundary and up to 0.55 ms late; a flip in flight holds the report for up to half a refresh, asked every
 * millisecond; dwm's image is there 1.8 to 2.6 ms behind the report unless one is untold, and its SHOW leaves at the first question a millisecond apart that finds the browser's GPU work done,
 * 3 to 3.5 ms behind the report. bright: a new brightness every so many us, 0 none. */
static struct flips flips(u32 mode, u32 at, u32 rtt, u32 seed, u32 bright)
{
    static struct aic a = {.max_irq = 4096};
    struct flips r = {0};
    struct dcp_flip_irq_stat st;
    u32 core[18], seq = 0, slot = 0, commits = 0, nlat = 0;
    bool infl = false, pend = false, hold = false;
    u64 o[6], start, poll = 0, arrive = 0, fence = 0, irq_at = 0, hold_t = 0, t_show = 0, next_bl = 0;
    double tick, last_gone = 0;

    rnd_s = seed;
    memset(&fw, 0, sizeof fw);
    fw.last = 0x12;
    aic = &a;
    line_vec = 0;
    lock_held = false;
    host_us = 1000000;
    zc_host_open(&fw.tx, &fw.rx, fw.txb, fw.rxb, fw.bltx, fw.blrx, 3456, 2234);
    CHECK_EQ(line_vec, 1046);
    dcp_flip_irq_set(mode == BY_IRQ);
    CHECK_EQ(hvc(DCPF_OP_GATE, DCPF_GATE_DEFAULT, 2, o), 0);
    CHECK(o[0] >> 33 & 1);
    for (u32 i = 0; i < 18; i++)
        core[i] = rnd(1000);
    fw.rtt = rtt;
    fw.period = 1000000 / 120.0;
    fw.deadline = 500;
    start = host_us;
    fw.t0 = (double)host_us + rnd(8000);
    tick = fw.t0 + 2 * fw.period - at;
    for (; host_us - start < 11000000; host_us += 10) {
        bool t = false, rep = false, warm = host_us - start < 1000000;

        for (u32 i = 0; i < 18; i++)
            if (host_us % 10000 / 10 == core[i])
                (void)dcp_flip_tick();
        fw_step();
        if (fw.commits != commits) {
            commits = fw.commits;
            if (!warm) {
                r.shown++;
                r.held += (u32)((fw.gone_at - last_gone) / fw.period + 0.5) - 1;
            }
            last_gone = fw.gone_at;
        }
        if (line_vec && fw.h != fw.t) {
            irq_at = irq_at ? irq_at : host_us + 10;
            if (host_us >= irq_at) {
                bool raise;
                u32 ev = 1u << 16 | line_vec;

                line_vec = 0;
                irq_at = 0;
                CHECK(dcp_flip_irq_event(ev, &raise));
            }
        }
        if (bright && host_us >= next_bl) {
            next_bl = host_us + bright;
            CHECK_EQ(hvc(DCPF_OP_BRIGHTNESS, 5000 + rnd(20000), 0, o), 0);
        }
        if ((double)host_us >= tick) {
            t = true;
            tick = fw.t0 + fw.period * (double)(long long)((tick + at - fw.t0) / fw.period + 1) - at + rnd(550);
        }
        if (arrive && host_us >= arrive) {
            arrive = 0;
            pend = true;
            poll = host_us;
        }
        if (!t && !((pend || hold) && host_us >= poll))
            continue;
        poll = host_us + 1000 + rnd(100);
        if (infl && hvc(DCPF_OP_STATUS, 0, 0, o) == 0 && (u32)o[1] == seq) {
            infl = false;
            if (!warm && o[3] - t_show < 8000) {
                r.lat_ms += (double)(o[3] - t_show) / 1000;
                nlat++;
            }
        }
        if (pend && !infl && host_us >= fence && hvc(DCPF_OP_SWAP, slot, 3456ull | 2234ull << 16 | (u64)DCPF_FMT_BGRA << 32, o) == 0) {
            seq = (u32)o[0];
            slot = (slot + 1) % 3;
            infl = true;
            pend = false;
            t_show = host_us;
        }
        if (hold && (!infl || host_us - hold_t >= 4166 || t)) {
            hold = false;
            rep = true;
        } else if (t && infl && t_show + 1500 < host_us) {
            hold = true;
            hold_t = host_us;
        } else if (t)
            rep = true;
        if (t && !warm)
            r.ticks++;
        if (!rep)
            continue;
        if (!warm)
            r.missing += infl || pend;
        if (!infl && !pend) {
            arrive = host_us + 1800 + rnd(800);
            fence = host_us + 3000 + rnd(500);
        }
    }
    dcp_flip_irq_stat(&st);
    CHECK(st.armed);
    CHECK_EQ(st.lost, 0); /* no question lost its reply */
    CHECK_EQ(fw.order, 0);
    CHECK(fw.commits - st.swaps <= 1);
    r.takes = st.takes;
    r.asked = st.asked;
    r.sets = fw.sets;
    r.lat_ms /= nlat ? nlat : 1;
    if (getenv("DCP_FLIPS"))
        fprintf(stderr, "mode %u at %u rtt %u seed %u bl %u: ticks %u missing %u shown %u held %u lat %.2f asked %.1f takes %u sets %u gets %u\n", mode, at, rtt, seed, bright, r.ticks, r.missing, r.shown,
                r.held, r.lat_ms, st.gone ? (double)st.asked / st.gone : 0, r.takes, fw.sets, fw.gets);
    return r;
}

/* from the ticks the model loses what was recorded, all of it at the panel */
TEST(panel_flips_from_the_ticks_miss_boundaries_as_recorded)
{
    u32 missing = 0, held = 0, ticks = 0;

    for (u32 k = 1; k <= 6; k++) { /* the phases of the cores' ticks were not recorded: 46 to 216 images of 1200 by them */
        struct flips r = flips(BY_TICK, 7300, 200, k * 77, 0);

        missing += r.missing;
        held += r.held;
        ticks += r.ticks;
        CHECK(r.lat_ms > 3.8 && r.lat_ms < 4.7);
        CHECK(r.missing > 30 && r.missing < 300);
    }
    CHECK(held > missing - 12 && held < missing + 12);
    CHECK(ticks > 7190 && ticks < 7210);
}

/* by the interrupt none, with a DCP that answers in up to 0.3 ms (each of the three commands; on hardware 0.6 to 0.8 ms for all of them, 2026-11-25) and the tick where its lock puts it */
TEST(panel_flips_by_the_interrupt_miss_none)
{
    for (u32 rtt = 200; rtt <= 300; rtt += 50)
        for (u32 at = 6700; at <= 7600; at += 300)
            for (u32 k = 1; k <= 6; k++) {
                struct flips r = flips(BY_IRQ, at, rtt, k * 77, 0);

                CHECK_EQ(r.missing, 0);
                CHECK_EQ(r.held, 0);
                CHECK(r.takes > 3 * r.shown);
            }
}

/* A brightness command goes out while a question is at the DCP and takes the next number: the question's reply must still be taken (else it counts as lost after 200 ms and no swap is asked about
 * again in this boot), the set must arrive and the read back be answered */
TEST(brightness_and_flips_share_the_session)
{
    for (u32 mode = BY_TICK; mode <= BY_IRQ; mode++)
        for (u32 k = 1; k <= 6; k++) {
            struct flips r = flips(mode, 7000, 250, k * 77, 40000);

            CHECK(r.sets > 200);
            CHECK(mode == BY_TICK || r.missing <= 2);
        }
    (void)flips(BY_IRQ, 7000, 250, 77, 1000000);
    CHECK(fw.gets >= 9); /* a value that stays is read back once */
}

static void settle(u32 us)
{
    for (u64 end = host_us + us; host_us < end; host_us += 10) {
        bool raise;

        fw_step();
        if (line_vec && fw.h != fw.t) {
            line_vec = 0;
            CHECK(dcp_flip_irq_event(1u << 16 | 1046, &raise));
        }
    }
}

/* without a single tick: a swap and its end, the boot framebuffer (the zero-copy GOP) back on the panel; a busy service leaves the line masked and the next poll takes over; the switch */
TEST(the_line_alone_ends_a_swap_and_brings_the_gop_back)
{
    static struct aic a = {.max_irq = 4096};
    struct dcp_flip_irq_stat st;
    u64 o[6];
    bool raise;

    aic = &a;
    memset(&fw, 0, sizeof fw);
    fw.last = 0x12;
    fw.rtt = 250;
    fw.period = 1000000 / 120.0;
    fw.t0 = (double)host_us;
    zc_host_open(&fw.tx, &fw.rx, fw.txb, fw.rxb, fw.bltx, fw.blrx, 3456, 2234);
    CHECK_EQ(hvc(DCPF_OP_GATE, DCPF_GATE_DEFAULT, 2, o), 0);
    CHECK_EQ(hvc(DCPF_OP_SWAP, 1, 3456ull | 2234ull << 16 | (u64)DCPF_FMT_BGRA << 32, o), 0);
    settle(20000);
    CHECK_EQ(fw.commits, 1);
    CHECK_EQ(hvc(DCPF_OP_STATUS, 0, 0, o), 0);
    CHECK_EQ(o[1], 1);
    CHECK_EQ(o[4] & 0xff, 1);
    CHECK_EQ(hvc(DCPF_OP_SWAP, DCPF_SLOT_GOP, 0, o), 0);
    settle(20000);
    CHECK_EQ(hvc(DCPF_OP_STATUS, 0, 0, o), 0);
    CHECK_EQ(o[1], 2);
    CHECK_EQ(o[4] & 0xff, DCPF_SLOT_GOP);

    CHECK_EQ(line_vec, 1046);
    CHECK(!dcp_flip_irq_event(1u << 16 | 1045, &raise));
    lock_held = true;
    line_vec = 0;
    CHECK(dcp_flip_irq_event(1u << 16 | 1046, &raise));
    CHECK_EQ(line_vec, 0);
    lock_held = false;
    (void)dcp_flip_tick();
    CHECK_EQ(line_vec, 1046);
    dcp_flip_irq_set(false);
    line_vec = 0;
    CHECK(dcp_flip_irq_event(1u << 16 | 1046, &raise));
    (void)dcp_flip_tick();
    CHECK_EQ(line_vec, 0);
    dcp_flip_irq_set(true);
    (void)dcp_flip_tick();
    CHECK_EQ(line_vec, 1046);
    dcp_flip_irq_stat(&st);
    CHECK(st.busy == 1 && st.on && !st.parked);
}
