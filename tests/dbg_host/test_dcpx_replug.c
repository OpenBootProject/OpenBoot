// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* An external display pulled and plugged again, on the real dcpx.c and dcpx_el2.c (dcpx_host_sess.c, dcpx_host_el2.c) with a model of the display
 * processor and of the Windows driver obtb around them.
 *
 * The model of the DCP: its AFK writer puts every entry on a 128-byte border of a 0x1e80-byte ring and wraps to 0 (seen on the machine on 2026-12-26: read
 * pointer 0x1e40, write pointer 0), it sends one port call at a time and waits for its reply, and it reads the doorbell's ring up to the write pointer
 * whatever the doorbell says (read in the firmware). The order and the entry sizes of the port calls are the recorded ones.
 * The recorded failure: the reader took the end of the ring for a tail without a header, went on at 0 although the write pointer stood there, and answered the
 * whole last lap a second time; the replies filled the mailbox and the session was given up. */
#include "dbg_test.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dcpx_hostshim.h"
#include "dcpx_allow.h"
#undef __asm__
#undef volatile

u64 host_us;
void *adt;
struct aic *aic;
volatile enum exc_guard_t exc_guard;
volatile int exc_count;
struct boot_args cur_boot_args;
u64 mem_size_actual;

u64 ticks_to_usecs(u64 t) { return t / 24; }
u64 timeout_calculate(u32 us) { return host_us + us; }
bool timeout_expired(u64 end) { return host_us >= end; }
void dc_civac_range(void *a, size_t n) { (void)a; (void)n; }
bool spin_trylock(spinlock_t *l) { (void)l; return true; }
void spin_lock(spinlock_t *l) { (void)l; }
void spin_unlock(spinlock_t *l) { (void)l; }
int debug_printf(const char *f, ...) { (void)f; return 0; }
int parse(void *b, size_t n, struct dcp_parse_ctx *c) { (void)b; (void)n; (void)c; return -1; }
int parse_epic_service_init(struct dcp_parse_ctx *h, char **n, char **c, s64 *u) { (void)h; (void)n; (void)c; (void)u; return -1; }
int dcpx_access_check(u64 pa, u64 len, unsigned acc, const struct tbsvc_win **row) { (void)pa; (void)len; (void)acc; (void)row; return 0; }
const struct dcpx_allow_inst *dcpx_allow_inst(unsigned n)
{
    static const struct dcpx_allow_inst in = {.asc = 0};

    return n ? NULL : &in;
}
static u32 line_vec; /* the mailbox line the AIC has unmasked, 0 none */
void aic_unmask_irq(u32 irq) { line_vec = irq; }

/* ---- the model of the display processor ---- */

#define RB_SZ   0x1e80u
#define FIFO    16u
#define MAGIC   0x20504f49u
#define OPQ     256u

enum { OP_CALL, OP_REPLY, OP_LOG };
struct op {
    u32 kind, id, arg;
    u64 t_us;
    struct dcpx_entry cmd;
    u8 body[0x140];
};

static struct {
    struct host_ep ib, port;
    u8 sl[8 * 128];
    u64 a2i[FIFO], i2a[1024];
    u32 a2i_ep[FIFO], i2a_ep[1024];
    u32 a2i_n, i2a_h, i2a_t;
    bool blocked;    /* the DCP does not take messages from its mailbox */
    bool mute;       /* the DCP takes them but does not answer commands */
    bool a2i_over;   /* the AP wrote into a full mailbox */
    bool waiting;    /* a port call is out */
    u32 wait_id;
    u8 seq, ctr;
    u32 calls, replies, wrong; /* port calls sent, replies that matched, replies nobody waited for */
    u32 bad_ptr;     /* a doorbell or a ring that does not parse */
    struct op q[OPQ];
    u32 qh, qn;
    bool display;    /* displayRequest is held */
    bool req_twice;  /* a second displayRequest without a release: the DCP would keep the old link */
} fw;

static u32 r32p(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static void w32p(u8 *p, u32 v) { memcpy(p, &v, 4); }

static int io_rd32(u64 pa, u32 *v)
{
    *v = 0;
    if (pa == 0x8110)
        *v = (fw.a2i_n >= FIFO ? 1u << 16 : 0) | (!fw.a2i_n ? 1u << 17 : 0);
    if (pa == 0x8114)
        *v = fw.i2a_h == fw.i2a_t ? 1u << 17 : 0;
    return 0;
}
u32 host_rd32(u64 a)
{
    u32 v = 0;

    if (a == 0x8114)
        (void)io_rd32(a, &v);
    return v;
}
static int io_wr32(u64 pa, u32 v) { (void)pa; (void)v; return 0; }
static int io_rd64(u64 pa, u64 *v)
{
    *v = pa == 0x8830 ? fw.i2a[fw.i2a_h % 1024] : fw.i2a_ep[fw.i2a_h % 1024];
    if (pa == 0x8838)
        fw.i2a_h++;
    return 0;
}
static int io_wr64(u64 pa, u64 v)
{
    static u64 m;

    if (pa == 0x8800)
        m = v;
    if (pa == 0x8808) {
        if (fw.a2i_n >= FIFO) {
            fw.a2i_over = true;
            return 0;
        }
        fw.a2i[fw.a2i_n] = m;
        fw.a2i_ep[fw.a2i_n++] = (u32)v;
    }
    return 0;
}
static const struct dcpx_io io = {io_rd32, io_wr32, io_rd64, io_wr64, NULL, 0, 0, 0, ""};

static void fw_msg(u32 ep, u64 m)
{
    CHECK(fw.i2a_t - fw.i2a_h < 1024);
    fw.i2a[fw.i2a_t % 1024] = m;
    fw.i2a_ep[fw.i2a_t++ % 1024] = ep;
}

static u32 ring_free(const struct host_ring *r)
{
    u32 rp = r32p(r->hdr + 0x80), wp = r32p(r->hdr + 0x100);

    return wp >= rp ? RB_SZ - (wp - rp) : rp - wp;
}

/* one entry into the ring the AP reads; bell: the doorbell too */
static void fw_put(struct host_ep *e, u32 ep, const u8 *d, u32 n, bool bell)
{
    struct host_ring *r = &e->rx;
    u32 wp = r32p(r->hdr + 0x100), at = wp;

    CHECK(ring_free(r) > 2 * ALIGN_UP(n + 16, 128)); /* the DCP asserts when its ring is full */
    if (wp + 16 + n > RB_SZ) {
        w32p(r->buf + wp, MAGIC);
        w32p(r->buf + wp + 4, n);
        at = 0;
    }
    memset(r->buf + at, 0, 16);
    w32p(r->buf + at, MAGIC);
    w32p(r->buf + at + 4, n);
    memcpy(r->buf + at + 16, d, n);
    wp = ALIGN_UP(at + 16 + n, 128);
    if (wp >= RB_SZ)
        wp = 0;
    w32p(r->hdr + 0x100, wp);
    if (bell)
        fw_msg(ep, 0x85ull << 48 | wp);
}

/* the recorded entry sizes: 112, 128, 144 and 256 bytes */
static u32 call_data(u32 id)
{
    switch (id) {
        case 0: case 1: case 5: case 6: return 0x10;
        case 3: case 0xd: return 0x30;
        case 0x15: return 0xa0;
        default: return 0x20;
    }
}

static void fw_call(u32 id, u32 arg, bool bell)
{
    u8 d[0x140] = {0};
    u32 dl = call_data(id), n = 0x20 + 0x40 + dl;

    d[0] = fw.ctr++;
    d[2] = 1; /* channel */
    w32p(d + 4, n - 8);
    d[0x10] = 0xc0;
    d[0x11] = DCPX_CLASS_COMMAND;
    d[0x19] = ++fw.seq;
    w32p(d + 0x1c, 0x40 + dl);
    w32p(d + 0x24, id);
    w32p(d + 0x28, dl);
    w32p(d + 0x2c, DCPX_SVC_MAGIC);
    d[0x20 + 0x40 + (dl > 0x10 ? 0x10 : 0)] = (u8)arg;
    fw_put(&fw.port, 0x2c, d, n, bell);
    fw.calls++;
    fw.wait_id = id;
    fw.waiting = true;
}

static struct op *fw_op(u32 kind, u32 id, u32 arg)
{
    struct op *o = &fw.q[(fw.qh + fw.qn++) % OPQ];

    CHECK(fw.qn < OPQ);
    memset(o, 0, sizeof *o);
    o->kind = kind;
    o->id = id;
    o->arg = arg;
    o->t_us = host_us;
    return o;
}

static void fw_reply_op(const struct dcpx_entry *e, u32 ep)
{
    struct op *o;

    if (fw.mute)
        return;
    o = fw_op(OP_REPLY, ep, 0);
    o->cmd = *e;
    memcpy(o->body, e->body, e->blen < sizeof o->body ? e->blen : sizeof o->body);
}

/* the swap commands: the queue of the DCP and the panel behind it (the flip tests) */
static struct {
    bool on;
    u32 id, rtt;                /* the swap in the making; us from a command to its reply */
    double period, t0, deadline; /* us: the boundaries t0 + k * period; a commit less than deadline in front of one misses it */
    double gone_at;             /* the newest swap leaves the queue */
    u32 commits;
} pan;
static double boundary(double t) /* the first one at or after t */
{
    double k = (t - pan.t0) / pan.period, i = (double)(long long)k;

    return pan.t0 + pan.period * (i < k ? i + 1 : i);
}

static void fw_command(u32 ep, const struct dcpx_entry *e)
{
    static const u8 train[] = {0xa, 0x15, 7, 0xd, 7, 0xd, 0xf, 5, 0xc, 9, 6, 0xc, 3};
    u32 op = ep == 0x2c ? r32p(e->body + 4) : r32p(e->body);

    if (ep != 0x2c) {
        fw_reply_op(e, ep);
        if (pan.on && op == DCPX_IB_SWAP_BEGIN)
            pan.id++;
        if (pan.on && op == DCPX_IB_SWAP_END) {
            pan.gone_at = boundary((double)host_us + pan.rtt + pan.deadline);
            pan.commits++;
        }
        return;
    }
    switch (op) {
        case DCPX_AP_DISPLAY_REQUEST:
            fw.req_twice |= fw.display;
            fw.display = true;
            fw_op(OP_CALL, 0x1a, 0);
            fw_op(OP_CALL, 0x12, 0);
            fw_op(OP_CALL, 0, 0);
            fw_reply_op(e, ep);
            break;
        case DCPX_AP_HPD:
            fw_reply_op(e, ep);
            if (e->body[0x50] && fw.display) {
                for (u32 i = 0; i < sizeof train; i++)
                    fw_op(OP_CALL, train[i], train[i] == 9 ? 0x1e : 0);
                fw_op(OP_LOG, 0, 0);
            }
            break;
        case DCPX_AP_DISPLAY_RELEASE:
            if (fw.display) {
                fw_op(OP_CALL, 5, 0);
                fw_op(OP_CALL, 9, 0);
                fw_op(OP_CALL, 6, 0);
                fw_op(OP_CALL, 1, 0);
            }
            fw.display = false;
            fw_reply_op(e, ep);
            break;
        default:
            fw_reply_op(e, ep);
    }
}

/* the ring the AP writes: up to the write pointer, whatever the doorbell said */
static void fw_ring(struct host_ep *h, u32 ep)
{
    struct host_ring *r = &h->tx;

    for (;;) {
        u32 rp = r32p(r->hdr + 0x80), wp = r32p(r->hdr + 0x100), n;
        struct dcpx_entry e;

        if (rp == wp)
            return;
        if (r32p(r->buf + rp) != MAGIC) {
            fw.bad_ptr++;
            return;
        }
        n = r32p(r->buf + rp + 4);
        if (n > RB_SZ - rp - 16)
            rp = 0;
        if (dcpx_entry_parse(r->buf + rp + 16, n, &e)) {
            fw.bad_ptr++;
        } else if (e.cls == DCPX_CLASS_REPLY) {
            u32 id = r32p(e.body + 4);

            if (fw.waiting && e.seq == fw.seq && id == fw.wait_id) {
                fw.waiting = false;
                fw.replies++;
            } else {
                fw.wrong++;
            }
        } else if (e.cls == DCPX_CLASS_COMMAND) {
            fw_command(ep, &e);
        }
        rp = ALIGN_UP(rp + 16 + n, 128);
        w32p(r->hdr + 0x80, rp >= RB_SZ ? 0 : rp);
    }
}

static void ib_list(u8 *rx, u32 op)
{
    static const u32 t[6] = {1, 3840, 2160, 60u << 16, 0x40, 0}, c[6] = {1, 1, DCPX_COLOR_W2_SDR, DCPX_COLOR_ENC_RGB, DCPX_COLOR_BITS_8BPC, 0};

    if (op != 4 && op != 5)
        return;
    w32p(rx, op);
    w32p(rx + 4, 36);
    w32p(rx + 8, 1);
    memcpy(rx + 12, op == 4 ? t : c, 24);
}

static void fw_step(void)
{
    static const char ok[] = "Link training ret=0x0";

    if (fw.blocked)
        return;
    for (u32 i = 0; i < fw.a2i_n; i++)
        if (fw.a2i[i] >> 48 == 0xa2) {
            if (fw.a2i_ep[i] == 0x2c)
                fw_ring(&fw.port, 0x2c);
            else if (fw.a2i_ep[i] == 0x23)
                fw_ring(&fw.ib, 0x23);
            else
                fw.bad_ptr++;
        }
    fw.a2i_n = 0;
    while (fw.qn && !fw.waiting) {
        struct op *o = &fw.q[fw.qh % OPQ];
        u8 f[0x200];
        u32 n, opc = 0;

        if (pan.on && o->kind == OP_REPLY && host_us < o->t_us + pan.rtt)
            return;
        fw.qh++;
        fw.qn--;
        if (o->kind == OP_CALL) {
            fw_call(o->id, o->arg, true);
        } else if (o->kind == OP_LOG) {
            memset(fw.sl, 0, 128);
            memcpy(fw.sl + 8, "dptx", 4);
            memcpy(fw.sl + 32, ok, sizeof ok);
            fw_msg(2, 5ull << 52);
        } else {
            struct host_ep *h = o->id == 0x2c ? &fw.port : &fw.ib;

            if (o->cmd.oob) {
                memcpy(h->rxb, o->body, 0x40); /* the header echoed */
                opc = r32p(o->body);
                if (o->id == 0x23)
                    ib_list(h->rxb, opc);
                if (pan.on && opc == DCPX_IB_SWAP_BEGIN)
                    w32p(h->rxb + 0x14, pan.id);
            }
            n = o->cmd.oob ? dcpx_frame_reply(f, sizeof f, fw.ctr++, &o->cmd, NULL, 0, o->cmd.rxbuf, 0x100) : dcpx_frame_reply(f, sizeof f, fw.ctr++, &o->cmd, o->body, 0x10, 0, 0);
            if (pan.on && o->id == 0x23 && r32p(o->body) == 0x13 && (double)host_us < pan.gone_at)
                w32p(f + 0x1c, 0xe00002bcu); /* still current or pending */
            fw_put(h, o->id, f, n, true);
        }
    }
}

/* ---- the model of the Windows driver obtb ---- */

static unsigned g_d;       /* the display the tunnel is bound to, 0 none */
static bool g_serve = true; /* obtb answers the forwarded calls */

static unsigned g_stage(unsigned *state)
{
    struct dcpx_req r = {.op = DCPF_OP_PROBE, .display = 1, .sess = 0, .route = DCPX_ROUTE_EXT};
    u64 a[5] = {0}, o[6];

    CHECK_EQ(dcpx_el2_ext(&r, a, NULL, o), 0);
    if (state)
        *state = (unsigned)(o[1] & 0xff);
    return (unsigned)(o[0] >> DCPX_PROBE_STAGE_SHIFT) & 0xf;
}

static void g_calls(void)
{
    struct dcpx_req r = {.op = DCPX_OP_DPX_CALL_GET, .display = 1, .sess = 0, .route = DCPX_ROUTE_EXT};
    u64 a[5] = {0}, o[6];

    if (!g_serve || dcpx_el2_ext(&r, a, NULL, o) || !(o[0] >> 31 & 1))
        return;
    r.op = DCPX_OP_DPX_REPLY;
    a[0] = o[0] & 0xffff;
    a[1] = o[1];
    (void)dcpx_el2_ext(&r, a, NULL, o);
}

static void run(u64 us)
{
    for (u64 end = host_us + us; host_us < end; host_us += 50) {
        dcpx_el2_tick();
        fw_step();
        g_calls();
    }
}

static s32 g_up(void)
{
    struct dcpx_req r = {.op = DCPX_OP_DPX_TUNNEL, .route = DCPX_ROUTE_SVC};
    u64 o[6];
    s32 rc = dcpx_el2_svc(&r, 3 | 1u << DCPX_TUN_DIR_SHIFT | DCPX_TUN_FLAG_FWD << DCPX_TUN_FLAGS_SHIFT, 0, o);

    g_d = rc ? 0 : (unsigned)o[0];
    return rc;
}

/* the tunnel goes: DPX_TUNNEL down, then the driver serves until the link is idle, 6.5 s at most. The time it took, 0 = not idle */
static u64 g_down(void)
{
    struct dcpx_req r = {.op = DCPX_OP_DPX_TUNNEL, .display = 1, .sess = 0, .route = DCPX_ROUTE_EXT};
    u64 a[5] = {3}, o[6], t0 = host_us;
    unsigned st;

    CHECK_EQ(dcpx_el2_ext(&r, a, NULL, o), 0);
    g_d = 0;
    while (host_us - t0 < 6500000) {
        run(50);
        st = g_stage(NULL);
        if (st == DCPX_LK_IDLE)
            return host_us - t0;
    }
    return 0;
}

static unsigned state(void)
{
    unsigned s;

    g_stage(&s);
    return s;
}

/* a session as the attach leaves it; the rings stand at `at` */
static void boot(u32 at)
{
    memset(&fw, 0, sizeof fw);
    g_d = 0;
    g_serve = true;
    host_us = 1000000;
    for (u32 i = 0; i < 4; i++) {
        struct host_ring *r = i & 1 ? (i & 2 ? &fw.port.tx : &fw.ib.tx) : (i & 2 ? &fw.port.rx : &fw.ib.rx);

        w32p(r->hdr, RB_SZ);
        w32p(r->hdr + 0x80, at);
        w32p(r->hdr + 0x100, at);
    }
    dcpx_host_adopt(&io, &fw.ib, &fw.port, fw.sl, sizeof fw.sl);
}

static void healthy(void)
{
    CHECK_EQ(state(), DCPX_ST_MODESET);
    CHECK_EQ(g_stage(NULL), DCPX_LK_LINKED);
    CHECK_EQ(fw.wrong, 0);   /* no call was answered twice */
    CHECK_EQ(fw.bad_ptr, 0);
    CHECK(!fw.a2i_over);
    CHECK(!fw.req_twice);
    CHECK_EQ(dcpx_info(dcpx_sess(0))->calls, fw.calls); /* and none was handled twice */
}

/* ---- the recorded failure ---- */

/* The boot's link and then the cable out and in: with the recorded sizes the reader reaches the end of the ring within the first replugs of a boot. */
TEST(replug_recorded_calls_ring_end)
{
    boot(0);
    CHECK_EQ(g_up(), 0);
    run(300000);
    healthy();
    for (u32 i = 0; i < 12; i++) {
        CHECK(g_down());
        CHECK_EQ(g_up(), 0);
        run(300000);
        healthy();
    }
}

/* where the ring stands when the cable goes must not matter: every start position, six replugs each */
TEST(replug_from_every_ring_position)
{
    for (u32 at = 0; at < RB_SZ; at += 128) {
        boot(at);
        CHECK_EQ(g_up(), 0);
        run(200000);
        for (u32 i = 0; i < 6; i++) {
            CHECK(g_down());
            CHECK_EQ(g_up(), 0);
            run(200000);
        }
        healthy();
    }
}

/* the reader at the end of the ring with nothing new: rptr 0x1e40 as recorded, wptr 0, the old lap still in the buffer */
TEST(rx_end_of_ring_is_not_a_second_lap)
{
    struct dcpx_sess *s = dcpx_sess(0);
    u32 before;

    boot(0);
    for (u32 i = 0; r32p(fw.port.rx.hdr + 0x100) != RB_SZ - 0x100; i++) { /* 0x15 takes 0x180, 9 takes 0x100, 6 takes 0x80 */
        fw_call(i & 1 ? 9 : 6, 0, true);
        run(100);
        if (r32p(fw.port.rx.hdr + 0x100) > RB_SZ - 0x100)
            break;
    }
    if (r32p(fw.port.rx.hdr + 0x100) == RB_SZ - 0x80)
        fw_call(6, 0, true);
    else
        fw_call(9, 0, true);
    run(200);
    CHECK_EQ(r32p(fw.port.rx.hdr + 0x100), 0);
    before = dcpx_info(s)->calls;
    CHECK_EQ(before, fw.calls);
    CHECK_EQ(r32p(fw.port.rx.hdr + 0x80), 0);
    /* the machine as it stood: a reader that was left at 0x1e40 */
    w32p(fw.port.rx.hdr + 0x80, 0x1e40);
    memset(fw.port.rx.buf + 0x1e40, 0, 0x40);
    fw_msg(0x2c, 0x85ull << 48);
    run(200);
    CHECK_EQ(dcpx_info(s)->calls, before);
    CHECK_EQ(r32p(fw.port.rx.hdr + 0x80), 0);
    CHECK_EQ(state(), DCPX_ST_ATTACHED);
    fw_call(7, 0, true); /* and the next real call is read at 0 */
    run(200);
    CHECK_EQ(dcpx_info(s)->calls, before + 1);
    CHECK_EQ(fw.wrong, 0);
}

/* ---- a mailbox that is not emptied ---- */

/* the DCP leaves its mailbox alone for a second in the middle of the calls and of the log: nothing is lost, the session lives */
TEST(full_mailbox_for_a_second_keeps_the_session)
{
    boot(0x400);
    CHECK_EQ(g_up(), 0);
    run(300);
    fw.blocked = true;
    for (u32 i = 0; i < 100; i++) /* log lines, each wants its acknowledgement */
        fw_msg(2, 5ull << 52);
    run(1000000);
    CHECK(fw.a2i_n == FIFO);
    CHECK(state() != DCPX_ST_DEAD);
    CHECK_EQ(dcpx_txq(dcpx_sess(0))->stalls, 1);
    fw.blocked = false;
    run(400000);
    healthy();
    CHECK_EQ(dcpx_info(dcpx_sess(0))->syslog_lines, 101); /* all 100 and the training line */
    CHECK_EQ(dcpx_txq(dcpx_sess(0))->n, 0);
    CHECK_EQ(dcpx_txq(dcpx_sess(0))->refused, 0);
}

/* more entries than one pass takes behind ONE doorbell, and a reply ring without room: the rest is read later, in order, nothing is dropped */
TEST(burst_of_calls_behind_one_doorbell)
{
    struct dcpx_sess *s = dcpx_sess(0);

    boot(0);
    fw.blocked = true;
    for (u32 round = 0; round < 4; round++) {
        while (ring_free(&fw.port.rx) > 0x400)
            fw_call(6, 0, false);
        fw_msg(0x2c, 0x85ull << 48 | r32p(fw.port.rx.hdr + 0x100));
        run(5000);
        CHECK_EQ(state(), DCPX_ST_ATTACHED);
        CHECK(ring_free(&fw.port.tx) >= 128); /* never full to the brim */
        if (ring_free(&fw.port.rx) <= 0x400)
            break;
    }
    CHECK(dcpx_info(s)->calls < fw.calls); /* the reply ring held the reader back */
    fw.blocked = false;
    fw.waiting = false;
    run(20000);
    CHECK_EQ(dcpx_info(s)->calls, fw.calls);
    CHECK_EQ(fw.wrong + fw.replies, fw.calls); /* every call got one reply */
    CHECK_EQ(state(), DCPX_ST_ATTACHED);
}

/* ---- late and missing replies ---- */

/* the driver does not answer a forwarded call, the cable goes, the answer never comes: the next plug works */
TEST(unanswered_forwarded_call_then_replug)
{
    boot(0x1000);
    CHECK_EQ(g_up(), 0);
    run(200000);
    g_serve = false;
    (void)g_down(); /* 9, 6, 1 are answered by the expiry */
    g_serve = true;
    run(3000000);
    CHECK_EQ(g_stage(NULL), DCPX_LK_IDLE);
    CHECK_EQ(g_up(), 0);
    run(400000);
    healthy();
}

/* the cable goes in the middle of the training */
TEST(unplug_in_the_middle_of_the_training)
{
    for (u32 at = 0; at < 3000; at += 150) {
        boot(0x1d00);
        CHECK_EQ(g_up(), 0);
        run(at);
        CHECK(g_down());
        CHECK_EQ(g_up(), 0);
        run(400000);
        healthy();
    }
}

/* the DCP answers a command after its bound: the old reply is not taken for the new one's */
TEST(late_replies_are_dropped_by_their_number)
{
    boot(0);
    CHECK_EQ(g_up(), 0);
    run(200000);
    fw.blocked = true;
    (void)g_down(); /* release and hpd give up after 2 s each */
    CHECK_EQ(g_stage(NULL), DCPX_LK_IDLE);
    CHECK_EQ(state(), DCPX_ST_ATTACHED);
    fw.blocked = false;
    run(100000); /* the DCP reads both commands now and answers them */
    CHECK_EQ(g_up(), 0);
    run(400000);
    CHECK_EQ(state(), DCPX_ST_MODESET);
}

/* ---- a session that was given up comes back ---- */

static void break_ring(void)
{
    u32 w = r32p(fw.port.rx.hdr + 0x100);

    w32p(fw.port.rx.buf + w, 0xdeadbeef);
    w32p(fw.port.rx.hdr + 0x100, w + 128 >= RB_SZ ? 0 : w + 128);
    fw_msg(0x2c, 0x85ull << 48);
    run(200);
}

TEST(dead_session_comes_back_at_the_unplug)
{
    boot(0x200);
    CHECK_EQ(g_up(), 0);
    run(200000);
    healthy();
    break_ring();
    CHECK_EQ(state(), DCPX_ST_DEAD);
    run(1000000);
    CHECK_EQ(state(), DCPX_ST_DEAD); /* nothing by itself: one try per plug event */
    CHECK(g_down());                 /* the DCP is told to let the display go, as at any unplug */
    CHECK_EQ(state(), DCPX_ST_ATTACHED);
    CHECK_EQ(g_up(), 0);
    run(400000);
    healthy();
}

/* the session breaks while nothing is plugged in: the plug itself brings it back */
TEST(dead_idle_session_comes_back_at_the_plug)
{
    boot(0x200);
    break_ring();
    CHECK_EQ(state(), DCPX_ST_DEAD);
    CHECK_EQ(g_up(), 0);
    run(400000);
    healthy();
}

/* a session that breaks again at once is left alone for the pause, and a DCP that crashed for good */
TEST(dead_session_one_try_per_event_with_a_pause)
{
    boot(0x200);
    break_ring();
    CHECK_EQ(g_up(), 0);
    run(100);
    break_ring();
    CHECK_EQ(state(), DCPX_ST_DEAD);
    CHECK_EQ(g_up(), DCPF_E_NO_PIPE); /* within the pause */
    host_us += 1000000;
    (void)g_down();
    CHECK_EQ(state(), DCPX_ST_ATTACHED);

    boot(0x200);
    dcpx_sess(0)->z.crashed = true;
    run(200);
    CHECK_EQ(state(), DCPX_ST_DEAD);
    host_us += 10000000;
    CHECK_EQ(g_up(), DCPF_E_NO_PIPE);
    CHECK_EQ(state(), DCPX_ST_DEAD);
}

/* ---- the display is off, the lid is closed ---- */

/* The driver takes the mode away (display off, lid): the link may be retrained by the DCP meanwhile; the cable goes in that state, twice in a row. */
TEST(replug_twice_while_the_display_is_off)
{
    for (u32 at = 0; at < RB_SZ; at += 256) {
        boot(at);
        CHECK_EQ(g_up(), 0);
        run(200000);
        fw_op(OP_CALL, 5, 0); /* the DCP takes the link down by itself: its own power saving */
        fw_op(OP_CALL, 9, 0);
        fw_op(OP_CALL, 6, 0);
        run(50000);
        for (u32 i = 0; i < 2; i++) {
            CHECK(g_down());
            CHECK_EQ(g_up(), 0);
            run(i ? 300000 : 700); /* the second unplug comes in the middle of the bring-up */
        }
        healthy();
    }
}

/* ---- flips at 120 Hz: the times of the trace of 2026-12-26 (TestUFO, a 4K display at 120.04 Hz alone, driver 1.4.556.0) ----
 * Recorded over 1203 ticks: 15 without a new image, 15 flips whose end came after the second tick, SHOW to commit 4.78 ms, commit to the end 3.03 ms, 2.09 questions a swap. */

struct flips {
    u32 ticks, missing, late; /* driver: ticks without a new image; of those with a flip in flight that was told already */
    u32 shown, held;          /* panel: images; boundaries that kept the old one */
    u32 takes;
    double commit_ms, gone_ms, asked; /* SHOW to commit; commit to the end as EL2 sees it; questions a swap */
};
enum { FLIPS_TICKS, FLIPS_IRQ, FLIPS_NO_LINE /* switched on, but the line never fires */ };

static u32 rnd_s;
static u32 rnd(u32 n)
{
    rnd_s = rnd_s * 1103515245u + 12345u;
    return (rnd_s >> 8) % n;
}

static s32 g_flip(u32 op, u32 slot, u64 o[6])
{
    struct dcpx_req r = {.op = op, .display = 1, .sess = 0, .route = DCPX_ROUTE_EXT};
    u64 a[5] = {0};
    s32 rc;

    if (op == DCPF_OP_SWAP) {
        a[0] = slot;
        a[1] = 3840ull | 2160ull << 16 | (u64)DCPF_FMT_BGRA << 32;
        a[2] = 3840 * 4;
    }
    rc = dcpx_el2_ext(&r, a, NULL, o);
    if (op == DCPF_OP_SWAP && rc == DCPF_OK)
        (void)dcpx_el2_kick(0); /* as the HVC of el2_guest.c */
    return rc;
}

/* Ten seconds behind one of warming up. 18 cores tick every 10 ms at the phases of `seed`; the DCP answers a command after rtt us. The driver: a tick `lead` us and 0 to 0.55 ms behind the panel's
 * boundary, a flip told at the first tick after its SHOW, the next SHOW when the last flip has ended, asked for at the tick and every millisecond. dwm: an image 1.5 to 2.5 ms behind a tick, none
 * while one is untold. */
static struct flips flips(u32 mode, u32 lead, u32 rtt, u32 seed)
{
    static struct aic a = {.max_irq = 4096};
    struct flips r = {0};
    struct dcpx_el2_stat st;
    u32 core[18], seq = 0, slot = 0, commits = 0;
    bool infl = false, told = false, pend = false;
    u64 o[6], next_poll = 0, arrive = 0, irq_at = 0, start;
    double tick, last_gone = 0;

    rnd_s = seed;
    memset(&pan, 0, sizeof pan);
    aic = &a;
    line_vec = 0;
    boot(0);
    CHECK_EQ(g_up(), 0);
    run(300000);
    healthy();
    dcpx_el2_irq_set(mode != FLIPS_TICKS);
    dcpx_host_flip_ready(3840 * 4, ALIGN_UP(3840 * 4 * 2160, 0x4000));
    run(1000);
    for (u32 i = 0; i < 18; i++)
        core[i] = rnd(1000);
    pan.on = true;
    pan.rtt = rtt;
    pan.period = 1000000 / 120.041;
    pan.deadline = 500;
    pan.t0 = (double)host_us + rnd(10000);
    start = host_us;
    tick = pan.t0 + pan.period + lead;
    for (; host_us - start < 11000000; host_us += 10) {
        bool t = false, warm = host_us - start < 1000000;

        for (u32 i = 0; i < 18; i++)
            if (host_us % 10000 / 10 == core[i])
                (void)dcpx_el2_tick();
        fw_step();
        if (pan.commits != commits) {
            commits = pan.commits;
            if (!warm) {
                r.shown++;
                r.held += (u32)((pan.gone_at - last_gone) / pan.period + 0.5) - 1;
            }
            last_gone = pan.gone_at;
        }
        if (mode == FLIPS_IRQ && line_vec && fw.i2a_h != fw.i2a_t) {
            irq_at = irq_at ? irq_at : host_us + 10;
            if (host_us >= irq_at) {
                u32 ports, ev = 1u << 16 | line_vec;

                line_vec = 0;
                irq_at = 0;
                CHECK(dcpx_el2_irq_event(ev, &ports));
            }
        }
        if (arrive && host_us >= arrive) {
            arrive = 0;
            pend = true;
            next_poll = host_us;
        }
        if ((double)host_us >= tick) {
            t = true;
            tick = pan.t0 + pan.period * (double)(long long)((tick - pan.t0) / pan.period + 1) + lead + rnd(550);
        }
        if (!t && !(pend && host_us >= next_poll))
            continue;
        next_poll = host_us + 1000;
        if (infl && g_flip(DCPF_OP_STATUS, 0, o) == DCPF_OK && (u32)o[1] == seq)
            infl = false;
        if (pend && !infl && g_flip(DCPF_OP_SWAP, slot, o) == DCPF_OK) {
            seq = (u32)o[0];
            slot = (slot + 1) % 3;
            infl = true;
            told = pend = false;
        }
        if (!t)
            continue;
        if (!warm) {
            r.ticks++;
            r.late += infl && told;
            r.missing += told || pend;
        }
        told = seq != 0;
        if (!pend)
            arrive = host_us + 1500 + rnd(1000);
    }
    pan.on = false;
    dcpx_el2_stat(0, &st);
    CHECK(!st.irq_storm);
    CHECK_EQ(st.xf_fail, 0);
    CHECK_EQ(st.latch.n_lost, 0);
    r.takes = st.irq_takes;
    r.commit_ms = st.xf_lat_avg_us / 1000.0;
    r.gone_ms = st.latch.n_gone ? (double)st.latch.lat_sum / st.latch.n_gone / 1000 : 0;
    r.asked = st.latch.n_gone ? (double)st.latch.asked / st.latch.n_gone : 0;
    if (getenv("DCPX_FLIPS"))
        fprintf(stderr, "mode %u lead %u rtt %u seed %u: ticks %u missing %u late %u shown %u held %u commit %.2f gone %.2f asked %.2f takes %u\n", mode, lead, rtt, seed, r.ticks, r.missing, r.late,
                r.shown, r.held, r.commit_ms, r.gone_ms, r.asked, r.takes);
    return r;
}

/* Without the interrupt the model gives the recorded numbers: every loss is a flip that missed its boundary. The phases of the 18 ticks were not recorded and decide the count: of 300 random sets with a
 * DCP that answers in 0.9 ms, 36 have the recorded three times, and these lose 0 to 63, 14 in the middle. This is one of them. */
TEST(flips_from_the_ticks_lose_images_as_recorded)
{
    struct flips r = flips(FLIPS_TICKS, 2200, 900, 82);

    CHECK(r.ticks > 1195 && r.ticks < 1205);
    CHECK(r.commit_ms > 4.5 && r.commit_ms < 5.1);
    CHECK(r.gone_ms > 2.7 && r.gone_ms < 3.4);
    CHECK(r.asked > 1.9 && r.asked < 2.4);
    CHECK(r.missing >= 10 && r.missing <= 20);
    CHECK_EQ(r.late, r.missing);
    CHECK_EQ(r.takes, 0);
}

/* with it none, wherever the cores' ticks and the driver's tick lie and however slow the DCP is */
TEST(flips_by_the_mailbox_interrupt_lose_none)
{
    static const u32 rtt[] = {250, 600, 900, 1000};

    for (u32 i = 0; i < 4; i++)
        for (u32 lead = 1100; lead <= 3300; lead += 1100)
            for (u32 k = 1; k <= 8; k++) {
                struct flips r = flips(FLIPS_IRQ, lead, rtt[i], k * 77);

                CHECK_EQ(r.missing, 0);
                CHECK(r.held <= 1);
                CHECK(r.takes > 3 * r.shown);
            }
}

/* a line that never fires costs nothing: the ticks go on */
TEST(flips_with_a_dead_line_are_as_before)
{
    u32 off = 0, dead = 0;

    for (u32 k = 1; k <= 24; k++) {
        struct flips b = flips(FLIPS_NO_LINE, 2200, 900, k);

        CHECK_EQ(b.takes, 0);
        dead += b.missing;
        off += flips(FLIPS_TICKS, 2200, 900, k).missing;
    }
    CHECK(dead <= off + off / 10);
}

/* the line is unmasked only while the display flips, and not after a storm or with the switch off */
TEST(mailbox_line_is_masked_outside_a_flip_core)
{
    static struct aic a = {.max_irq = 4096};
    struct dcpx_el2_stat st;
    u32 ports;

    aic = &a;
    line_vec = 0;
    boot(0);
    CHECK_EQ(g_up(), 0);
    run(300000);
    CHECK_EQ(line_vec, 0); /* linked, no flip core */
    dcpx_host_flip_ready(3840 * 4, ALIGN_UP(3840 * 4 * 2160, 0x4000));
    run(1000);
    CHECK_EQ(line_vec, 0x466);
    CHECK(dcpx_el2_irq_armed());
    CHECK(!dcpx_el2_irq_event(1u << 16 | 0x467, &ports)); /* another line, and an IPI */
    CHECK(!dcpx_el2_irq_event(4u << 16 | 0x466, &ports));
    line_vec = 0;
    CHECK(dcpx_el2_irq_event(1u << 16 | 0x466, &ports));
    CHECK_EQ(line_vec, 0x466); /* the mailbox is empty: unmasked again */
    dcpx_el2_irq_set(false);
    line_vec = 0;
    CHECK(dcpx_el2_irq_event(1u << 16 | 0x466, &ports));
    run(1000);
    CHECK_EQ(line_vec, 0);
    CHECK(!dcpx_el2_irq_armed());
    dcpx_el2_irq_set(true);
    run(1000);
    CHECK_EQ(line_vec, 0x466);
    for (u32 i = 0; i <= DCPF_IRQ_STORM_MAX; i++) {
        line_vec = 0;
        CHECK(dcpx_el2_irq_event(1u << 16 | 0x466, &ports));
    }
    CHECK_EQ(line_vec, 0);
    run(20000);
    CHECK_EQ(line_vec, 0);
    dcpx_el2_stat(0, &st);
    CHECK(st.irq_storm);
}
