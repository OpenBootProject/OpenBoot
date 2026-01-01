/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The RTKit management power messages (rtkit.c's MGMT_MSG_AP_PWR_STATE, MGMT_MSG_IOP_PWR_STATE and their acks), pure: the shutdown handshake a driver sends
 * before it hands its coprocessor to the next owner. m1n1's rtkit.c: "AP power should always go to QUIESCED, otherwise rebooting doesn't work", then the IOP
 * follows; the next owner's first message (IOP_PWR_STATE, state 0x220) starts the handshake over. Message layout: type in bits 59:52, state in 15:0, endpoint 0.
 */

#ifndef RTKIT_PWR_H
#define RTKIT_PWR_H

#include "types.h"

#define RTKIT_PWR_MSG_IOP     6   /* IOP_PWR_STATE */
#define RTKIT_PWR_MSG_IOP_ACK 7   /* IOP_PWR_STATE_ACK */
#define RTKIT_PWR_MSG_AP      0xb /* AP_PWR_STATE and its ack */
#define RTKIT_PWR_QUIESCED    0x10
#define RTKIT_PWR_INIT        0x220 /* what the driver's first message of a boot carries */

enum rtkit_pwr_ack { RTKIT_ACK_NONE, RTKIT_ACK_AP, RTKIT_ACK_IOP };

static inline u64 rtkit_pwr_ap_msg(u32 state)
{
    return (u64)RTKIT_PWR_MSG_AP << 52 | state;
}

static inline u64 rtkit_pwr_iop_msg(u32 state)
{
    return (u64)RTKIT_PWR_MSG_IOP << 52 | state;
}

/* Is the management message m (endpoint 0) the acknowledgement of a power state, and which; *state is the state it reports. Any other endpoint or type: NONE. */
static inline enum rtkit_pwr_ack rtkit_pwr_ack_kind(u32 ep, u64 m, u32 *state)
{
    u32 type = (u32)(m >> 52) & 0xff;

    if (ep != 0)
        return RTKIT_ACK_NONE;
    *state = (u32)m & 0xffff;
    return type == RTKIT_PWR_MSG_AP ? RTKIT_ACK_AP : type == RTKIT_PWR_MSG_IOP_ACK ? RTKIT_ACK_IOP : RTKIT_ACK_NONE;
}

#endif
