/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The RTKit client of the native ANS path: the ASC mailbox, the SART (v4) and the management protocol, in the order and with the values of
 * openboot/src/rtkit.c, asc.c and sart.c, which run on Mac17,8. Only what the ANS needs: the system endpoints, no application endpoint.
 * Handoff forms measured on hardware (runs ans-m0-3, ans-m0b-1): a start is answered with HELLO only by a coprocessor whose previous owner went to
 * QUIESCED (or slept it); a session left up answers nothing. Pure: no library call but memset, no globals, no print. */
#include "obans.h"

#ifdef OBANS_NATIVE

#define STEP_US 50u
#define SEND_WAIT_US 200000u  /* asc_send: the A2I mailbox may be full this long */
#define HELLO_WAIT_US 1000000u
#define MSG_WAIT_US 1000000u
#define POWER_WAIT_US 5000000u

static u32 asc_rd32(struct obans *a, u32 off)
{
    return a->io.rd32(a->io.ctx, ANSN_R_ASC, off);
}

static bool asc_send(struct obans *a, u64 msg0, u32 ep)
{
    for (u32 waited = 0; asc_rd32(a, ANSN_ASC_A2I_CONTROL) & ANSN_ASC_MBOX_FULL; waited += STEP_US) {
        if (waited >= SEND_WAIT_US)
            return false;
        a->io.stall_us(a->io.ctx, STEP_US);
    }
    OBANS_WMB();
    a->io.wr64(a->io.ctx, ANSN_R_ASC, ANSN_ASC_A2I_SEND0, msg0);
    a->io.wr64(a->io.ctx, ANSN_R_ASC, ANSN_ASC_A2I_SEND1, ep);
    return true;
}

static bool asc_recv(struct obans *a, u64 *msg0, u32 *ep)
{
    if (asc_rd32(a, ANSN_ASC_I2A_CONTROL) & ANSN_ASC_MBOX_EMPTY)
        return false;
    *msg0 = a->io.rd64(a->io.ctx, ANSN_R_ASC, ANSN_ASC_I2A_RECV0);
    *ep = (u32)a->io.rd64(a->io.ctx, ANSN_R_ASC, ANSN_ASC_I2A_RECV1);
    OBANS_RMB();
    a->rtk.n_rx++;
    return true;
}

static bool asc_recv_wait(struct obans *a, u64 *msg0, u32 *ep, u32 wait_us)
{
    for (u32 waited = 0;; waited += STEP_US) {
        if (asc_recv(a, msg0, ep))
            return true;
        if (waited >= wait_us)
            return false;
        a->io.stall_us(a->io.ctx, STEP_US);
    }
}

/* ---- SART v4 ---- */

static u32 sart_rd(struct obans *a, u32 off)
{
    return a->io.rd32(a->io.ctx, ANSN_R_SART, off);
}

static void sart_wr(struct obans *a, u32 off, u32 v)
{
    a->io.wr32(a->io.ctx, ANSN_R_SART, off, v);
}

static void sart_snapshot(struct obans *a) /* entries that are set now belong to someone else (iBoot): never touched */
{
    a->rtk.sart_protected = a->rtk.sart_ours = 0;
    for (u32 i = 0; i < ANSN_SART_ENTRIES; i++)
        if (sart_rd(a, ANSN_SART4_CONFIG(i)))
            a->rtk.sart_protected |= 1u << i;
}

static bool sart_allow(struct obans *a, u64 pa, u32 bytes)
{
    if ((pa & 4095u) || (bytes & 4095u) || !bytes)
        return false;
    for (u32 i = 0; i < ANSN_SART_ENTRIES; i++) {
        if ((a->rtk.sart_protected | a->rtk.sart_ours) >> i & 1)
            continue;
        if (sart_rd(a, ANSN_SART4_CONFIG(i)))
            continue;
        sart_wr(a, ANSN_SART4_PADDR(i), (u32)(pa >> 12));
        sart_wr(a, ANSN_SART4_SIZE(i), bytes >> 12);
        sart_wr(a, ANSN_SART4_CONFIG(i), ANSN_SART4_FLAGS_ALLOW);
        a->rtk.sart_ours |= 1u << i;
        return true;
    }
    return false;
}

void ans_rtk_drop_buffers(struct obans *a)
{
    for (u32 i = 0; i < ANSN_SART_ENTRIES; i++) {
        if (!(a->rtk.sart_ours >> i & 1))
            continue;
        sart_wr(a, ANSN_SART4_PADDR(i), 0);
        sart_wr(a, ANSN_SART4_SIZE(i), 0);
        sart_wr(a, ANSN_SART4_CONFIG(i), 0);
    }
    a->rtk.sart_ours = 0;
    a->rtk.pool_used = 0;
    memset(a->rtk.buf, 0, sizeof(a->rtk.buf));
}

/* ---- system endpoints ---- */

/* a buffer request (type 1: size in 4 KiB pages in bits 51:44, an address in bits 41:0 when the coprocessor brings its own): cut from the pool, allowed in
 * the SART, answered with the same word plus the address. The ANS never brings its own (no DART on this path); one that did is refused. */
static bool buffer_request(struct obans *a, u32 ep, u64 msg, struct obans_buf *b)
{
    u32 pages = (u32)((msg >> 44) & 0xFF), bytes = (pages << 12), need = (bytes + ANSN_ALIGN - 1) & ~(ANSN_ALIGN - 1);
    u64 addr = msg & ((1ull << 42) - 1), pa;
    if (addr || !pages || b->len || need > a->mem.rtkpool.len - a->rtk.pool_used)
        return false;
    pa = a->mem.rtkpool.pa + a->rtk.pool_used;
    memset(a->mem.rtkpool.va + a->rtk.pool_used, 0, need);
    if (!sart_allow(a, pa, need)) {
        a->rtk.why = ANS_RTK_SART;
        return false;
    }
    b->va = a->mem.rtkpool.va + a->rtk.pool_used;
    b->pa = pa;
    b->len = need;
    a->rtk.pool_used += need;
    return asc_send(a, ANSN_MSG_TYPE_PREP(ANSN_MSG_BUFFER_REQUEST) | ((u64)pages << 44) | pa | a->ninf.asc_dram_mask, ep);
}

/* one received message of a system endpoint; false: the session is over (crash, or a request that cannot be served) */
static bool handle(struct obans *a, u64 msg, u32 ep)
{
    u32 type = ANSN_MSG_TYPE(msg);
    switch (ep) {
    case ANSN_EP_MGMT:
        if (type == ANSN_MGMT_IOP_PWR_ACK)
            a->rtk.iop_power = (u32)(msg & 0xFFFF);
        else if (type == ANSN_MGMT_AP_PWR)
            a->rtk.ap_power = (u32)(msg & 0xFFFF);
        else
            a->rtk.n_unknown++;
        return true;
    case ANSN_EP_SYSLOG:
        if (type == ANSN_MSG_BUFFER_REQUEST)
            return buffer_request(a, ep, msg, &a->rtk.buf[1]);
        if (type == ANSN_MSG_SYSLOG_LOG) { /* every line is acked with the message itself; the text stays in the buffer */
            a->rtk.n_syslog++;
            return asc_send(a, msg, ep);
        }
        if (type != ANSN_MSG_SYSLOG_INIT)
            a->rtk.n_unknown++;
        return true;
    case ANSN_EP_CRASHLOG:
        if (type != ANSN_MSG_BUFFER_REQUEST) {
            a->rtk.n_unknown++;
            return true;
        }
        if (!a->rtk.buf[0].len)
            return buffer_request(a, ep, msg, &a->rtk.buf[0]);
        a->rtk.crashed = true; /* the second request on this endpoint is the crash report */
        a->rtk.why = ANS_RTK_CRASH;
        return false;
    case ANSN_EP_IOREPORT:
        if (type == ANSN_MSG_BUFFER_REQUEST)
            return buffer_request(a, ep, msg, &a->rtk.buf[2]);
        if (type == 0x8 || type == 0xC) /* unknown but must be acked */
            return asc_send(a, msg, ep);
        a->rtk.n_unknown++;
        return true;
    default: /* oslog, debug, anything else: read and dropped, as rtkit.c does */
        a->rtk.n_unknown++;
        return true;
    }
}

bool ans_rtk_poll(struct obans *a)
{
    u64 msg;
    u32 ep;
    if (a->rtk.crashed)
        return false;
    while (asc_recv(a, &msg, &ep)) {
        if (ep >= 0x20) /* no application endpoint is started */
            continue;
        if (!handle(a, msg, ep)) {
            if (!a->rtk.why)
                a->rtk.why = ANS_RTK_BUFFER;
            a->rtk.crashed = true; /* a session whose request was not served is not usable either */
            return false;
        }
    }
    return true;
}

static bool wait_power(struct obans *a, const u32 *field, u32 want, u32 wait_us)
{
    for (u32 waited = 0; *field != want; waited += STEP_US) {
        if (!ans_rtk_poll(a) || waited >= wait_us)
            return false;
        if (*field == want)
            break;
        a->io.stall_us(a->io.ctx, STEP_US);
    }
    return true;
}

static int fail(struct obans *a, u32 why)
{
    if (!a->rtk.why)
        a->rtk.why = why;
    return -7;
}

int ans_rtk_start(struct obans *a)
{
    static const u8 eps[] = {ANSN_EP_DEBUG, ANSN_EP_CRASHLOG, ANSN_EP_SYSLOG, ANSN_EP_IOREPORT, ANSN_EP_OSLOG}; /* the start order of rtkit.c */
    u64 msg;
    u32 ep, have = 0, ver, lo, hi;
    bool done = false;

    memset(&a->rtk, 0, sizeof(a->rtk));
    sart_snapshot(a);
    a->io.wr32(a->io.ctx, ANSN_R_ASC, ANSN_ASC_CPU_CONTROL, asc_rd32(a, ANSN_ASC_CPU_CONTROL) | ANSN_ASC_CPU_RUN);
    if (!asc_send(a, ANSN_MSG_TYPE_PREP(ANSN_MGMT_IOP_PWR) | ANSN_PWR_INIT, ANSN_EP_MGMT))
        return fail(a, ANS_RTK_SEND);
    if (!asc_recv_wait(a, &msg, &ep, HELLO_WAIT_US) || ep != ANSN_EP_MGMT || ANSN_MSG_TYPE(msg) != ANSN_MGMT_HELLO)
        return fail(a, ANS_RTK_NO_HELLO); /* a session the previous owner left up answers nothing: do not reset the coprocessor from here */
    lo = (u32)(msg & 0xFFFF), hi = (u32)((msg >> 16) & 0xFFFF);
    if (lo > ANSN_RTKIT_MAX_VER || hi < ANSN_RTKIT_MIN_VER)
        return fail(a, ANS_RTK_VERSION);
    ver = hi < ANSN_RTKIT_MAX_VER ? hi : ANSN_RTKIT_MAX_VER;
    if (!asc_send(a, ANSN_MSG_TYPE_PREP(ANSN_MGMT_HELLO_ACK) | ver | ((u64)ver << 16), ANSN_EP_MGMT))
        return fail(a, ANS_RTK_SEND);
    while (!done) { /* the endpoint map: 32 endpoints a message, each answered */
        u32 base;
        if (!asc_recv_wait(a, &msg, &ep, MSG_WAIT_US) || ep != ANSN_EP_MGMT || ANSN_MSG_TYPE(msg) != ANSN_MGMT_EPMAP)
            return fail(a, ANS_RTK_EPMAP);
        base = (u32)((msg >> 32) & 7);
        if (base == 0)
            have |= (u32)msg;
        done = (msg >> 51) & 1;
        if (!asc_send(a, ANSN_MSG_TYPE_PREP(ANSN_MGMT_EPMAP) | ((u64)base << 32) | (done ? 1ull << 51 : 1ull), ANSN_EP_MGMT))
            return fail(a, ANS_RTK_SEND);
    }
    for (u32 i = 0; i < sizeof(eps); i++) /* an announced endpoint this code does not know (0x0a on the ANS) stays unstarted */
        if (have >> eps[i] & 1)
            if (!asc_send(a, ANSN_MSG_TYPE_PREP(ANSN_MGMT_START_EP) | ((u64)eps[i] << 32) | 2u, ANSN_EP_MGMT))
                return fail(a, ANS_RTK_SEND);
    if (!wait_power(a, &a->rtk.iop_power, ANSN_PWR_ON, POWER_WAIT_US))
        return fail(a, ANS_RTK_POWER);
    if (!asc_send(a, ANSN_MSG_TYPE_PREP(ANSN_MGMT_AP_PWR) | ANSN_PWR_ON, ANSN_EP_MGMT)) /* this enables syslog */
        return fail(a, ANS_RTK_SEND);
    a->rtk.up = true;
    return 0;
}

void ans_rtk_attach(struct obans *a)
{
    memset(&a->rtk, 0, sizeof(a->rtk));
    a->rtk.sart_protected = 0xFFFFu; /* every entry is someone else's */
    a->rtk.iop_power = a->rtk.ap_power = ANSN_PWR_ON;
    a->rtk.up = true;
}

int ans_rtk_power_down(struct obans *a, u32 state, u32 wait_us)
{
    if (!a->rtk.up || a->rtk.crashed)
        return -7;
    a->rtk.up = false;
    /* AP power always goes to QUIESCED; then the IOP to the state asked for */
    if (!asc_send(a, ANSN_MSG_TYPE_PREP(ANSN_MGMT_AP_PWR) | ANSN_PWR_QUIESCED, ANSN_EP_MGMT) ||
        !wait_power(a, &a->rtk.ap_power, ANSN_PWR_QUIESCED, wait_us))
        return fail(a, ANS_RTK_POWER);
    if (!asc_send(a, ANSN_MSG_TYPE_PREP(ANSN_MGMT_IOP_PWR) | state, ANSN_EP_MGMT) || !wait_power(a, &a->rtk.iop_power, state, wait_us))
        return fail(a, ANS_RTK_POWER);
    if (state == ANSN_PWR_SLEEP)
        a->io.wr32(a->io.ctx, ANSN_R_ASC, ANSN_ASC_CPU_CONTROL, asc_rd32(a, ANSN_ASC_CPU_CONTROL) & ~ANSN_ASC_CPU_RUN);
    return 0;
}

#endif /* OBANS_NATIVE */
