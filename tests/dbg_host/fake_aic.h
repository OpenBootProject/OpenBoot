// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* A fake AIC and vGIC for the forwarder tests (usbpt_fwd): aic_ack pops queued event words and every aic_* / spi_line_now call is recorded in order. */
#ifndef FAKE_AIC_H
#define FAKE_AIC_H

#include "types.h"

enum fake_op { FAKE_ACK, FAKE_MASK, FAKE_UNMASK, FAKE_LINE };

struct fake_rec {
    enum fake_op op;
    u32 arg;
    bool level;
};

void fake_aic_reset(void);
void fake_aic_queue(u32 event);
unsigned fake_aic_count(enum fake_op op);
unsigned fake_aic_nrec(void);
const struct fake_rec *fake_aic_rec(unsigned i);

/* The vCPU el2_this_vcpu returns (reset to 0 by fake_aic_reset). */
void fake_aic_set_vcpu(u32 idx);

#endif
