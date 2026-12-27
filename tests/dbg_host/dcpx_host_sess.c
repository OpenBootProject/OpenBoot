// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The real dcpx.c on the host (see dcpx_hostshim.h). */
#include "dcpx_hostshim.h"
#include "../../openboot/src/dcpx/dcpx.c"

static void host_ring_up(struct ring *r, struct host_ring *h)
{
    r->hdr = h->hdr;
    r->buf = h->buf;
    r->bufsz = sizeof h->buf;
    r->ready = true;
}

void dcpx_host_open(struct dcpx_sess *s, const struct dcpx_io *io, const struct dcpx_handler *h, struct host_ep *ib, struct host_ep *port, u8 *syslog, u32 sl_len)
{
    struct host_ep *he[2] = {ib, port};

    memset(&s->info, 0, sizeof s->info);
    z_reset(s, io);
    s->z.h = h;
    s->z.flags = DCPX_F_NOWAIT;
    s->z.ap_sent = true;
    s->z.ap_power = 0x20;
    for (u32 i = 0; i < NEP; i++)
        s->z.e[i].svc_ch = -1;
    for (u32 i = 0; i < 2; i++) {
        struct afkep *E = &s->z.e[i];

        E->ep = i ? EP_PORT : EP_IBOOT;
        E->used = E->init_sent = E->started = true;
        host_ring_up(&E->tx, &he[i]->tx);
        host_ring_up(&E->rx, &he[i]->rx);
        E->txb_pa = E->txb_dva = (u64)he[i]->txb;
        E->rxb_pa = E->rxb_dva = (u64)he[i]->rxb;
        E->svc_ch = 1;
    }
    s->z.port = &s->z.e[1];
    s->z.port_ch = 1;
    s->z.sl_pa = s->z.sl_dva = (u64)syslog;
    s->z.sl_len = sl_len;
    s->z.sl_size = 96;
    s->info.attach_rc = 0;
}
