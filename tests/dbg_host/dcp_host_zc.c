// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "dcpx_hostshim.h"
#include "dcp_flip.h"
#include "iodev.h"
#include "lifeline.h"
#include "dcp_host_zc.h"
#include "../../openboot/src/dcp_zc.c"

static void ring_up(struct ring *r, struct zc_ring *h)
{
    memset(h, 0, sizeof *h);
    r->hdr = h->hdr;
    r->buf = h->buf;
    r->bufsz = sizeof h->buf;
    r->ready = true;
}

void zc_host_open(struct zc_ring *t, struct zc_ring *r, u8 *txb, u8 *rxb, u8 *bltx, u8 *blrx, u32 w, u32 h)
{
    u64 a[5] = {0}, o[6];
    bool raise;

    memset(&z, 0, sizeof z);
    memset(&res, 0, sizeof res);
    memset(&fl, 0, sizeof fl);
    memset(&fl_bl, 0, sizeof fl_bl);
    memset(&fl_storm, 0, sizeof fl_storm);
    fl_open = fl_irq_armed = fl_irq_parked = fl_irq_off = false;
    fl_irq_takes = fl_irq_busy = 0;
    fl_pend = DCPF_ACT_NONE;
    fl_i2a_vec = 1046;
    res_valid = res.swapped = true;
    z.asc = (asc_dev_t *)&z;
    z.init_sent = z.started = z.ap_sent = true;
    z.ap_power = 0x20;
    z.disp0_ch = 1;
    ring_up(&z.tx, t);
    ring_up(&z.rx, r);
    z.txb_pa = z.txb_dva = (u64)txb;
    z.rxb_pa = z.rxb_dva = (u64)rxb;
    z.bl.tx_pa = z.bl.tx_dva = (u64)bltx;
    z.bl.rx_pa = z.bl.rx_dva = (u64)blrx;
    z.width = w;
    z.height = h;
    z.stride = w * 4;
    z_mode_hz = 120;
    (void)dcp_flip_hvc(DCPF_OP_PROBE, a, o, NULL, &raise);
    for (u32 i = 0; i < 3; i++)
        dcpf_map_done(&fl, i, 0x900000000ull + i * 0x4000000ull, ALIGN_UP((u64)w * 4 * h, 0x4000));
}
