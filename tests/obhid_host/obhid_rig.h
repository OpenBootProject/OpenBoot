// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* A fake device for the core: window 0 is the mailbox, window 1 the DockChannel. */
#ifndef OBHID_RIG_H
#define OBHID_RIG_H

#include "obhid.h"

#define RIG_MB_MAX 128
#define RIG_DC_MAX 16384

struct rig_msg { uint64_t msg; uint32_t ep; };

struct rig {
    struct rig_msg in[RIG_MB_MAX];          /* I2A messages not read yet */
    uint32_t in_head, in_tail;
    struct rig_msg sent[RIG_MB_MAX];        /* A2I messages written, in order */
    uint32_t nsent;
    uint64_t send0;                         /* A2I_SEND0 waiting for its SEND1 */
    uint8_t dc[RIG_DC_MAX];                 /* DockChannel RX bytes */
    uint32_t dc_rd, dc_wr;
    uint32_t dc_tx_writes;                  /* every write into window 1 */
};

void rig_io(struct rig *r, struct obhid_io *io);
void rig_mb_push(struct rig *r, uint32_t ep, uint64_t msg);
void rig_dc_push_raw(struct rig *r, const uint8_t *p, uint32_t n);
void rig_dc_push_frame(struct rig *r, uint8_t iface, const uint8_t *payload, uint32_t n);

#endif
