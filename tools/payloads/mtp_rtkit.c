// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "result.h"

#define ASC 0x294600000ULL
#define MBOX 0x294608000ULL
#define POOL_IOVA 0x10000004000ULL
#define POOL_PAGES 16

struct rtkit_state {
    u64 next;
    u32 free16;
    u32 eps;
    u32 hello;
    u32 started;
    u32 iop_power;
    u32 ap_sent;
    u32 booted;
    u32 messages;
    u32 pool_fail;
    u32 unhandled;
};

static u64 ticks(void)
{
    u64 value;
    asm volatile("mrs %0, cntvct_el0" : "=r"(value));
    return value;
}

static u64 frequency(void)
{
    u64 value;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}

static int expired(u64 deadline)
{
    return (long)(ticks() - deadline) >= 0;
}

static int send(u32 ep, u64 message)
{
    u64 deadline = ticks() + frequency() / 10;
    while (payload_read32(MBOX + 0x110) & (1U << 16)) {
        if (expired(deadline))
            return -1;
    }
    asm volatile("dsb sy" ::: "memory");
    payload_write64(MBOX + 0x800, message);
    payload_write64(MBOX + 0x808, ep);
    return 0;
}

static u64 pool_alloc(struct rtkit_state *state, u32 pages4k)
{
    u32 pages16 = (pages4k + 3) / 4;
    if (!pages16)
        pages16 = 1;
    if (pages16 > state->free16) {
        state->pool_fail = 1;
        return 0;
    }
    u64 result = state->next;
    state->next += (u64)pages16 * 0x4000;
    state->free16 -= pages16;
    return result;
}

static int management(struct rtkit_state *state, u64 message)
{
    u32 type = (message >> 52) & 0xff;
    if (type == 1) {
        u64 min = message & 0xffff;
        u64 max = (message >> 16) & 0xffff;
        if (min > 12 || max < 11)
            return -1;
        if (max > 12)
            max = 12;
        state->hello = 1;
        return send(0, (2ULL << 52) | (max << 16) | max);
    }
    if (type == 8) {
        u32 base = (message >> 32) & 7;
        int done = (message >> 51) & 1;
        if (base == 0)
            state->eps |= (u32)message;
        u64 reply = (8ULL << 52) | ((u64)base << 32) | (done ? (1ULL << 51) : 1ULL);
        if (send(0, reply))
            return -1;
        if (done && !state->started) {
            static const u8 order[5] = {3, 1, 2, 4, 8};
            for (u32 i = 0; i < 5; i++) {
                if (state->eps & (1U << order[i])) {
                    if (send(0, (5ULL << 52) | ((u64)order[i] << 32) | 2))
                        return -1;
                }
            }
            state->started = 1;
        }
        return 0;
    }
    if (type == 7) {
        state->iop_power = message & 0xffff;
        if (state->iop_power == 0x20 && !state->ap_sent) {
            state->ap_sent = 1;
            return send(0, (0xbULL << 52) | 0x20);
        }
        return 0;
    }
    if (type == 0xb) {
        state->booted = 1;
        return 0;
    }
    state->unhandled++;
    return 0;
}

static int receive(struct rtkit_state *state, u32 ep, u64 message)
{
    state->messages++;
    if (ep == 0)
        return management(state, message);
    u32 type = (message >> 52) & 0xff;
    if (ep == 8) {
        if ((message >> 56) == 1 && !(message & ((1ULL << 48) - 1))) {
            u32 pages = (message >> 48) & 0xff;
            u64 address = pool_alloc(state, pages);
            if (!address)
                return -1;
            return send(ep, (1ULL << 56) | ((u64)pages << 48) | (address >> 12));
        }
    } else if ((ep == 1 || ep == 2 || ep == 3 || ep == 4) && type == 1) {
        if (message & ((1ULL << 44) - 1))
            return 0;
        u32 pages = (message >> 44) & 0xff;
        u64 address = pool_alloc(state, pages);
        if (!address)
            return -1;
        return send(ep, (1ULL << 52) | ((u64)pages << 44) | address);
    }
    if ((ep == 2 && type == 5) || (ep == 4 && (type == 8 || type == 0xc)))
        return send(ep, message);
    if (ep == 2 && type == 8)
        return 0;
    state->unhandled++;
    return 0;
}

u64 payload_main(struct payload_result *result)
{
    result->magic = PAYLOAD_MAGIC;
    struct rtkit_state state = {POOL_IOVA, POOL_PAGES};
    payload_stage(result, 1);
    payload_write32(MBOX + 0x114, payload_read32(MBOX + 0x114) & ~1U);
    u64 stop_deadline = ticks() + frequency() / 100;
    while (!(payload_read32(MBOX) & 3) && !expired(stop_deadline))
        ;
    payload_write32(ASC + 0x44, payload_read32(ASC + 0x44) & ~0x10U);
    payload_write32(ASC + 0x44, payload_read32(ASC + 0x44) & ~0x20U);
    stop_deadline = ticks() + frequency() / 10;
    while (!(payload_read32(ASC + 0x48) & 2) && !expired(stop_deadline))
        ;
    if (!(payload_read32(ASC + 0x48) & 2)) {
        payload_stage(result, 0x10);
        return 0x10;
    }
    payload_write32(MBOX + 0x114, payload_read32(MBOX + 0x114) | 1);
    payload_write32(ASC + 0x44, payload_read32(ASC + 0x44) | 0x10U);
    if (send(0, (6ULL << 52) | 0x220)) {
        payload_stage(result, 0x20);
        return 0x20;
    }
    payload_write32(ASC + 0x1004, 0x10);
    payload_write32(ASC + 0x1014, 1);
    payload_stage(result, 2);
    u64 deadline = ticks() + frequency() * 3;
    while (!state.booted && !state.pool_fail && !expired(deadline)) {
        if (!(payload_read32(MBOX + 0x114) & (1U << 17))) {
            u64 message = payload_read64(MBOX + 0x830);
            u32 ep = payload_read64(MBOX + 0x838) & 0xff;
            asm volatile("dsb sy" ::: "memory");
            if (receive(&state, ep, message)) {
                payload_stage(result, 0x30);
                break;
            }
        }
    }
    result->values[0] = payload_read32(ASC + 0x44);
    result->values[1] = payload_read32(ASC + 0x48);
    result->values[2] = payload_read32(MBOX + 0x110);
    result->values[3] = payload_read32(MBOX + 0x114);
    result->values[4] = state.hello;
    result->values[5] = state.eps;
    result->values[6] = state.started;
    result->values[7] = state.iop_power;
    result->values[8] = state.ap_sent;
    result->values[9] = state.booted;
    result->values[10] = state.messages;
    result->values[11] = state.next;
    result->values[12] = state.pool_fail;
    result->values[13] = state.unhandled;
    if (!state.booted) {
        if (result->stage != 0x30)
            payload_stage(result, 0x40);
        return result->stage;
    }
    payload_stage(result, 4);
    return 0;
}
