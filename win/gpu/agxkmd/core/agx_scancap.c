// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_scancap.h"

#include <string.h>
#include "agx_disp.h"

void agx_scancap_src_make(const struct agx_fflip *m, struct agx_scancap_src *s)
{
    const struct agx_fflip_frame *f = &m->shown_frame;
    struct agx_disp_plan p;

    memset(s, 0, sizeof *s);
    if (!m->live) {
        s->status = AGX_SCAN_OFF;
        return;
    }
    if (!m->shown_valid || m->leave || f->h == NULL) {
        s->status = AGX_SCAN_NO_FRAME;
        return;
    }
    s->seq = (uint32_t)m->n_done;
    s->addr = f->addr;
    s->pid = f->pid;
    s->handle = f->h;
    if (!f->desc_ok || !f->pa_ok || agx_disp_plan_make(&p, &f->desc, f->bytes, f->desc.width, f->desc.height, NULL) != AGX_OK) {
        s->status = AGX_SCAN_GONE;
        return;
    }
    s->status = AGX_SCAN_OK;
    s->pa = f->pa;
    s->w = p.sw;
    s->h = p.sh;
    s->swiz_rb = p.swiz_rb ? 1u : 0u;
    s->boot_route = m->shown_slot == AGX_DFLIP_SLOT_BOOT ? 1u : 0u;
    s->total = (uint32_t)p.span;
    if (p.how == AGX_DISP_COPY_DECODE) {
        s->compressed = 1;
        s->data_bytes = p.s.data_bytes;
        s->tag_bytes = p.s.tag_bytes;
    } else
        s->pitch = p.src_pitch;
}

uint32_t agx_scancap_chunk(const struct agx_scancap_src *s, uint32_t offset, uint32_t cap)
{
    uint32_t left;

    if (s->status != AGX_SCAN_OK || offset >= s->total)
        return 0;
    left = s->total - offset;
    return left < cap ? left : cap;
}

uint32_t agx_scancap_read(const struct agx_scancap_src *s, uint32_t offset, uint8_t *dst, uint32_t cap, agx_scancap_view_fn view, void *ctx)
{
    uint32_t n = agx_scancap_chunk(s, offset, cap);
    const uint8_t *src;

    if (n == 0)
        return 0;
    src = view(ctx, s->pa, s->total);
    if (src == NULL)
        return 0;
    memcpy(dst, src + offset, n);
    return n;
}
