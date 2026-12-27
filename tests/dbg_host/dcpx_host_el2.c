// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The real dcpx_el2.c on the host: the tick and the guest's calls on one session (see dcpx_hostshim.h). */
#include "dcpx_hostshim.h"
#include "../../openboot/src/dcpx/dcpx_el2.c"

void dcpx_host_adopt(const struct dcpx_io *hio, struct host_ep *ib, struct host_ep *port, u8 *syslog, u32 sl_len)
{
    memset(es, 0, sizeof es);
    memset(&sched, 0, sizeof sched);
    hot_mask = 0;
    irq_mask = 0;
    g_irq_on = true;
    for (unsigned n = 0; n < DCPX_NSESS; n++) {
        dcpx_svc_sess_init(&es[n].ss, fwd_answer, &es[n]);
        pub_bound[n] = 0;
        pub_mode[n] = 0;
    }
    es[0].gate_run = true;
    es[0].gate = DCPX_GATE_OK;
    dcpx_host_open(dcpx_sess(0), hio, &handler[0], ib, port, syslog, sl_len);
    usable_mask = 1;
    dp_ports = BIT(3);
}

void dcpx_host_flip_ready(u32 stride, u64 len)
{
    dcpx_sess(0)->info.slot_win = DCPX_SLOT_WIN_OK;
    for (u32 i = 0; i < 4; i++) {
        u32 slot = i < 3 ? i : DCPX_HOME_SLOT;

        es[0].x.slots.admitted[slot].pa = 0x900000000ull + slot * 0x4000000ull;
        es[0].x.slots.admitted[slot].len = len;
    }
    es[0].x.slots.home = true;
    es[0].x.slots.home_stride = stride;
    es[0].u5_vec = i2a_vec[0];
}
