/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See pmp_m5c.h. Main-core unit: linked only into PMP_M5C=1 non-RELEASE images. ApplePMPv2 only — no v1
 * Startup/Configure/Init words, no 0x46 host registry set, no dashboard write and no PM/CLPC vote exist here. */
#ifndef DBG_HOST /* a host test builds from a tree with no firmware build: no generated header there */
#include "../build/build_cfg.h" /* RELEASE */
#endif
#include "dbg/dbg_config.h"     /* PMP_M5C */

#if defined(PMP_M5C) && !defined(RELEASE)

#include "pmp_m5c.h"
#include "pmp_m5b_main.h"
#include "dbg/dbg_util.h" /* dbg_vsnprintf: the firmware libc has no vsnprintf */
#include "dart.h"
#include "iova.h"
#include "rtkit.h"
#include <stdarg.h>

struct out {
    char *buf;
    size_t cap, len;
};

static void __attribute__((format(printf, 2, 3))) add(struct out *o, const char *fmt, ...)
{
    va_list ap;
    size_t left = o->cap - o->len;
    int n;

    if (left <= 1)
        return;
    va_start(ap, fmt);
    n = dbg_vsnprintf(o->buf + o->len, (u32)left, fmt, ap);
    va_end(ap);
    o->len += (size_t)n < left ? (size_t)n : left - 1;
}

/* a cut text still ends in a newline */
static void finish(struct out *o)
{
    if (o->cap < 2) {
        o->buf[0] = 0;
        return;
    }
    if (o->len == 0 || o->buf[o->len - 1] != '\n') {
        if (o->len == o->cap - 1)
            o->len--;
        o->buf[o->len++] = '\n';
    }
    o->buf[o->len] = 0;
}

static u32 le32(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

static u64 le64(const u8 *p)
{
    return (u64)le32(p) | (u64)le32(p + 4) << 32;
}

static int m5c_stop(struct out *o, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    {
        size_t left = o->cap - o->len;
        int n;

        if (left > 1) {
            n = dbg_vsnprintf(o->buf + o->len, (u32)left, fmt, ap);
            o->len += (size_t)n < left ? (size_t)n : left - 1;
        }
    }
    va_end(ap);
    finish(o);
    return -1;
}

int pmp_m5c_step(struct pmp_m5c_io *io, u64 msg, char *log, size_t cap, struct pmp_m5c_state *st)
{
    struct out o = {log, cap, 0};
    u64 key = msg >> 48, dva, pa;
    u8 buf[0x50];

    if (st->phase == 0) {
        if (key != 0x10)
            return m5c_stop(&o, "pmp-m5c: refuse msg 0x%016llx (expected MEM_INIT)", (unsigned long long)msg);
        /* macOS-identical: no MEM_INIT window table on this machine, the firmware runs with count 0 */
        if (io->send(io->ctx, PMP_M5C_MSG_MEM_INIT_OK))
            return m5c_stop(&o, "pmp-m5c: send MEM_INIT reply fault");
        st->phase = 1;
        return 0;
    }
    /* the live firmware allocates before it sends REGISTRY_INIT (run pmp-m5c1-an: MEM_INIT, then MEM_ALLOC 0x4000):
     * the memory requests are served in either phase after MEM_INIT */
    if (st->phase == 1 && key != 0x12 && key != 0x14) {
        if (key != 0x30)
            return m5c_stop(&o, "pmp-m5c: refuse msg 0x%016llx (expected REGISTRY_INIT)", (unsigned long long)msg);
        dva = msg & 0xffffffffffffULL;
        pa = io->dva_to_pa(io->ctx, dva);
        if (pa == ~0ULL)
            return m5c_stop(&o, "pmp-m5c: registry buffer 0x%lx unmapped", (unsigned long)dva);
        if (io->read(io->ctx, pa, buf, 16))
            return m5c_stop(&o, "pmp-m5c: registry buffer read fault");
        st->value_buf = le64(buf);
        st->has_value_buf = 1;
        if (io->send(io->ctx, PMP_M5C_MSG_REG_INIT_OK))
            return m5c_stop(&o, "pmp-m5c: send REGISTRY_INIT reply fault");
        st->phase = 2;
        return 0;
    }

    switch (key) {
        case 0x32: { /* Advertise: 0x50 name buffer, name at +0 (<= 0x30), requested size at +0x40 */
            const void *data;
            u32 nlen = 0, reqsize, size, n;

            if (!st->has_value_buf)
                return m5c_stop(&o, "pmp-m5c: advertise before REGISTRY_INIT (no value buffer)");
            dva = msg & 0xffffffffffffULL;
            pa = io->dva_to_pa(io->ctx, dva);
            if (pa == ~0ULL)
                return m5c_stop(&o, "pmp-m5c: advertise buffer 0x%lx unmapped", (unsigned long)dva);
            if (io->read(io->ctx, pa, buf, sizeof buf))
                return m5c_stop(&o, "pmp-m5c: advertise buffer read fault");
            while (nlen < 0x30 && buf[nlen])
                nlen++;
            if (nlen == 0x30)
                return m5c_stop(&o, "pmp-m5c: advertise name is not NUL-terminated");
            reqsize = le32(buf + 0x40);
            /* m1n1 pmp_init.py Advertise, the host side proven on hardware: a request size of 0 is a pull, answered
             * with the WHOLE property (written to the value buffer, its length in the reply); a non-zero size is
             * the firmware publishing an entry of that size. Every Advertise takes the next index, 1-based, known
             * or not. Run pmp-m5c1-regs: capping the reply at the request size (0) left the firmware's registry
             * without pm-ptd-ranges and it faulted in its lookup. */
            n = reqsize;
            if (!reqsize && io->prop(io->ctx, (const char *)buf, nlen, &data, &size) && size) {
                if (size > PMP_M5C_VALUE_MAX)
                    return m5c_stop(&o, "pmp-m5c: property of 0x%x bytes is past the value buffer", size);
                pa = io->dva_to_pa(io->ctx, st->value_buf);
                if (pa == ~0ULL)
                    return m5c_stop(&o, "pmp-m5c: value buffer 0x%lx unmapped", (unsigned long)st->value_buf);
                if (io->write(io->ctx, pa, data, size))
                    return m5c_stop(&o, "pmp-m5c: value buffer write fault");
                n = size;
            }
            st->index++;
            if (io->send(io->ctx, PMP_M5C_MSG_ADVERTISE_OK | ((u64)(st->index & 0xffff) << 32) | n))
                return m5c_stop(&o, "pmp-m5c: send advertise reply fault");
            return 0;
        }
        case 0x34: /* registry entry teardown notify: echo the low-16 index (satisfies both readings) */
            if (io->send(io->ctx, PMP_M5C_MSG_RM_ENTRY_OK | (msg & 0xffff)))
                return m5c_stop(&o, "pmp-m5c: send remove-entry reply fault");
            return 0;
        case 0x36: /* registry set notify: nothing is applied in M5C1, the count is 0 */
            if (io->send(io->ctx, PMP_M5C_MSG_SET_ENTRY_OK))
                return m5c_stop(&o, "pmp-m5c: send set-entry reply fault");
            return 0;
        case 0x12: { /* MEM_ALLOC: normal EL2 RAM mapped into dart-pmp0, reply the DVA */
            u64 alloc_pa, alloc_dva = 0;

            alloc_pa = io->alloc(io->ctx, (u32)(msg & 0xffffff), &alloc_dva);
            if (!alloc_pa)
                return m5c_stop(&o, "pmp-m5c: mem alloc 0x%x failed", (u32)(msg & 0xffffff));
            if (io->send(io->ctx, PMP_M5C_MSG_MEM_ALLOC_OK | alloc_dva))
                return m5c_stop(&o, "pmp-m5c: send mem-alloc reply fault");
            return 0;
        }
        case 0x14: /* MEM_FREE: bare reply, the mapping is retained (no unmap exists) */
            if (io->release)
                io->release(io->ctx, msg & 0xffffffffffffULL);
            if (io->send(io->ctx, PMP_M5C_MSG_MEM_FREE_OK))
                return m5c_stop(&o, "pmp-m5c: send mem-free reply fault");
            return 0;
        default:
            return m5c_stop(&o, "pmp-m5c: refuse msg 0x%016llx", (unsigned long long)msg);
    }
}

/* The pump over a caller-held state. The serving phase does not end at the first quiet 300 ms on endpoint 0x20: the
 * firmware goes on to register its IOReport channels (system-endpoint traffic the receive seam answers) and pulls
 * more properties after that (run pmp-m5c1-adv: 16 pulls, then ioreport traffic that went unanswered once the pump
 * had returned). It ends after PMP_M5C_SERVE_MS of quiet polls in a row. */
static int m5c_pump_st(struct pmp_m5c_io *io, char *log, size_t cap, struct pmp_m5c_state *st)
{
    struct out o = {log, cap, 0};
    u64 start = io->now_ms ? io->now_ms(io->ctx) : 0;
    u64 msg;
    u32 n = 0, quiet = 0;

    for (;;) {
        int rc = io->recv(io->ctx, &msg, st->phase == 2 ? PMP_M5C_PUMP_IDLE_MS : PMP_M5C_INIT_WAIT_MS);

        if (rc < 0)
            return m5c_stop(&o, "pmp-m5c: recv fault");
        if (rc == 0) {
            if (st->phase != 2)
                return m5c_stop(&o, st->phase == 0 ? "pmp-m5c: no MEM_INIT (timeout)" : "pmp-m5c: no REGISTRY_INIT (timeout)");
            if (++quiet * PMP_M5C_PUMP_IDLE_MS >= PMP_M5C_SERVE_MS)
                return 0; /* the config builder's pulls are done */
            continue;
        }
        quiet = 0;
        if (pmp_m5c_step(io, msg, o.buf + o.len, o.cap - o.len, st) < 0)
            return -1; /* the stop line is already written */
        if (++n >= PMP_M5C_MAX_MSGS)
            return m5c_stop(&o, "pmp-m5c: pump message bound");
        if (io->now_ms && io->now_ms(io->ctx) - start > PMP_M5C_PUMP_OVERALL_MS)
            return m5c_stop(&o, "pmp-m5c: pump overall bound");
    }
}

int pmp_m5c_pump(struct pmp_m5c_io *io, char *log, size_t cap)
{
    struct pmp_m5c_state st = {0};

    return m5c_pump_st(io, log, cap, &st);
}

/* Keep answering for `ms` (quiet polls): the wait between the two PTD samples must not starve the firmware. */
static void m5c_serve_for(struct pmp_m5c_io *io, struct pmp_m5c_state *st, u32 ms)
{
    char scratch[160];
    u64 msg;

    for (u32 waited = 0; waited < ms;) {
        int rc = io->recv(io->ctx, &msg, PMP_M5C_PUMP_IDLE_MS);

        if (rc < 0)
            return;
        if (rc == 0)
            waited += PMP_M5C_PUMP_IDLE_MS;
        else if (pmp_m5c_step(io, msg, scratch, sizeof scratch, st) < 0)
            return;
    }
}

/* the 64-bit value+meta words of one PTD site as 32-bit reads, high word first */
static u64 rd64(pmp_m5b_rd32 rd, void *ctx, u64 pa)
{
    return (u64)rd(ctx, pa + 4) << 32 | rd(ctx, pa);
}

static void m5c_ptd(struct out *o, const char *tag, pmp_m5b_rd32 rd, void *ctx)
{
    if (!rd)
        return;
    add(o,
        "pmp-m5c: ptd %s pmp_status@10=0x%016llx meta=0x%016llx pmp_status@100=0x%016llx meta=0x%016llx "
        "dvfs_state=0x%016llx meta=0x%016llx\n",
        tag, (unsigned long long)rd64(rd, ctx, PMP_M5C_PTD_PMP_STATUS0_PA),
        (unsigned long long)rd64(rd, ctx, PMP_M5C_PTD_PMP_STATUS0_PA + 8),
        (unsigned long long)rd64(rd, ctx, PMP_M5C_PTD_PMP_STATUS100_PA),
        (unsigned long long)rd64(rd, ctx, PMP_M5C_PTD_PMP_STATUS100_PA + 8),
        (unsigned long long)rd64(rd, ctx, PMP_M5C_PTD_DVFS_STATE_PA),
        (unsigned long long)rd64(rd, ctx, PMP_M5C_PTD_DVFS_STATE_PA + 8));
}

static struct pmp_m5c_handover m5c_handover;

const struct pmp_m5c_handover *pmp_m5c_last(void)
{
    return &m5c_handover;
}

int pmp_m5c_main_run(char *text, size_t cap, struct pmp_m5c_io *io, pmp_m5b_rd32 rd, pmp_m5b_wait wait, void *wctx)
{
    struct pmp_m5b_devs devs;
    size_t used;
    struct out o;
    u64 status0[2], status100[2], dvfs[2];
    struct pmp_m5c_state st = {0};

    if (!text || cap < 2 || !io) {
        if (text && cap)
            text[0] = 0;
        return 0;
    }
    text[0] = 0;

    /* the M5B preparation/adoption and the sole RUN */
    if (!pmp_m5b_boot(text, cap, &devs, "pmp-m5c", &used))
        return 0; /* the partial line is written */
    o = (struct out){text, cap, used};
    io->ctx = &devs; /* the pump seams resolve their devices from this */
    if (!rtkit_start_ep(devs.rtk, 0x20)) {
        add(&o, "pmp-m5c: start ep 0x20 failed (partial, no pump)\n");
        finish(&o);
        return 0;
    }
    add(&o, "pmp-m5c: ep 0x20 started\n");

    if (m5c_pump_st(io, o.buf + o.len, o.cap - o.len, &st) != 0)
        return 0; /* the stop line is written: no retry, no undo */
    add(&o, "pmp-m5c: pump served\n");
    m5c_handover.devs = devs;
    m5c_handover.ok = 1;

    /* one liveness ping after the exchange; a missing ack is factual, not fatal */
    if (io->send(io->ctx, PMP_M5C_MSG_PING | (io->now_ms ? io->now_ms(io->ctx) & 0xffffffff : 0))) {
        add(&o, "pmp-m5c: ping send fault\n");
    } else {
        u64 msg = 0;
        int rc = io->recv(io->ctx, &msg, PMP_M5C_PING_WAIT_MS);

        if (rc == 1 && (msg >> 48) == 0x21)
            add(&o, "pmp-m5c: ping ok\n");
        else if (rc == 1)
            add(&o, "pmp-m5c: ping reply 0x%016llx\n", (unsigned long long)msg);
        else
            add(&o, "pmp-m5c: ping %s\n", rc < 0 ? "recv fault" : "missing");
    }

    /* the PTD witnesses twice at least 2 s apart; advancing meta is the service witness, a vote write is not
     * part of M5C1 */
    m5c_ptd(&o, "t0", rd, wctx);
    if (rd) {
        status0[0] = rd64(rd, wctx, PMP_M5C_PTD_PMP_STATUS0_PA + 8);
        status100[0] = rd64(rd, wctx, PMP_M5C_PTD_PMP_STATUS100_PA + 8);
        dvfs[0] = rd64(rd, wctx, PMP_M5C_PTD_DVFS_STATE_PA + 8);
    }
    /* the 2 s between the samples serve the firmware instead of sleeping; the wait seam only marks the gap */
    m5c_serve_for(io, &st, PMP_M5B_PTD_SAMPLE_MS);
    if (wait)
        wait(wctx, 0);
    m5c_ptd(&o, "t1", rd, wctx);
    if (rd) {
        status0[1] = rd64(rd, wctx, PMP_M5C_PTD_PMP_STATUS0_PA + 8);
        status100[1] = rd64(rd, wctx, PMP_M5C_PTD_PMP_STATUS100_PA + 8);
        dvfs[1] = rd64(rd, wctx, PMP_M5C_PTD_DVFS_STATE_PA + 8);
        if (status0[0] != status0[1] || status100[0] != status100[1] || dvfs[0] != dvfs[1])
            add(&o, "pmp-m5c: service meta advanced\n");
        else
            add(&o, "pmp-m5c: service meta stalled (partial, M5C2 not started)\n");
    }
    m5c_handover.st = st; /* after the last served message of this run */
    finish(&o);
    return 0;
}

#endif
