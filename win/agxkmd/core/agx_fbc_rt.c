// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* See agx_fbc_rt.h. Pure code. */
#include "agx_fbc_rt.h"
#include "agx_fbc.h"

static uint64_t ld64(const uint8_t *b)
{
    uint64_t v = 0;

    for (unsigned i = 0; i < 8; i++)
        v |= (uint64_t)b[i] << (8 * i);
    return v;
}
static void st64(uint8_t *b, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++)
        b[i] = (uint8_t)(v >> (8 * i));
}

agx_status agx_fbc_rt_desc_scan(uint8_t *seg, uint32_t seg_bytes, uint64_t rt_va, uint32_t rt_len, uint32_t flags, struct agx_fbc_rt_stat *st)
{
    struct agx_fbc_rt_stat z = {0};

    if (!seg || !st || (seg_bytes & 7))
        return AGX_EINVAL;
    for (uint32_t o = 0; o + 24 <= seg_bytes; o += 8) {
        const uint64_t w0 = ld64(seg + o), w1 = ld64(seg + o + 8), va = (w1 & 0xffffffffffull) << 4;

        if (!(w1 >> 63) || !((w0 >> 61) & 1) || va < rt_va || va >= rt_va + rt_len)
            continue;
        if (z.seen < AGX_FBC_RT_MAXLIST)
            z.off[z.seen] = o;
        z.seen++;
        if ((w0 & 0x0fffffffull) == 0x6880a22ull)
            z.n_tex++;
        else
            z.n_store++;
        if (flags & AGX_FBC_UNC_DESC) {
            st64(seg + o, w0 & ~(1ull << 61));
            st64(seg + o + 8, w1 & ~(1ull << 63));
            if (!(flags & AGX_FBC_UNC_KEEPTAG))
                st64(seg + o + 16, 0);
            z.patched++;
        }
    }
    *st = z;
    return AGX_OK;
}

agx_status agx_fbc_rt_fill(uint8_t *rt, uint32_t rt_bytes, uint32_t w, uint32_t h, unsigned fmt, const uint8_t *px, unsigned mode, uint32_t *tag_off)
{
    struct agx_fbc_surf s;
    agx_status st;

    if (!rt || !px || mode < AGX_FBC_FILL_SOLID || mode > AGX_FBC_FILL_PLAIN)
        return AGX_EINVAL;
    st = agx_fbc_layout(&s, w, h, fmt, 1, mode != AGX_FBC_FILL_PLAIN);
    if (st != AGX_OK)
        return st;
    if (mode == AGX_FBC_FILL_PLAIN) {
        if (rt_bytes < s.data_bytes)
            return AGX_EINVAL;
        st = agx_fbc_fill_plain(&s, px, rt, s.data_bytes);
        if (st == AGX_OK) {
            struct agx_fbc_surf c;

            if (agx_fbc_layout(&c, w, h, fmt, 1, 1) != AGX_OK || rt_bytes < (uint64_t)s.data_bytes + c.tag_bytes)
                return AGX_EINVAL;
            for (uint32_t i = 0; i < c.tag_bytes; i++)
                rt[s.data_bytes + i] = 0;
            if (tag_off)
                *tag_off = s.data_bytes;
        }
        return st;
    }
    if (rt_bytes < (uint64_t)s.data_bytes + s.tag_bytes)
        return AGX_EINVAL;
    if (tag_off)
        *tag_off = s.data_bytes;
    if (mode == AGX_FBC_FILL_SOLID)
        return agx_fbc_fill_solid(&s, px, rt, s.data_bytes, rt + s.data_bytes, s.tag_bytes);
    return agx_fbc_fill_raw(&s, px, rt, s.data_bytes, rt + s.data_bytes, s.tag_bytes); /* RAW: every subtile a raw record of px, raw tags */
}

agx_status agx_fbc_rt_replay_prep(uint8_t *stage, const uint32_t *off, const uint32_t *size, unsigned nseg, uint32_t rt_off, uint32_t rt_bytes, uint64_t rt_gpu, uint32_t w, uint32_t h,
                                  uint32_t flags, uint32_t rgba, struct agx_fbc_rt_stat *tot)
{
    struct agx_fbc_rt_stat t = {0};
    agx_status st = AGX_OK;

    if (!stage || !off || !size || !tot || !rt_bytes)
        return AGX_EINVAL;
    for (unsigned i = 0; i < nseg && st == AGX_OK; i++) {
        struct agx_fbc_rt_stat q;

        if (off[i] == rt_off)
            continue;
        st = agx_fbc_rt_desc_scan(stage + off[i], size[i] & ~7u, rt_gpu, rt_bytes, flags, &q);
        if (st != AGX_OK)
            break;
        for (unsigned k = 0; k < q.seen && t.seen + k < AGX_FBC_RT_MAXLIST && k < AGX_FBC_RT_MAXLIST; k++)
            t.off[t.seen + k] = q.off[k];
        t.seen += q.seen;
        t.patched += q.patched;
        t.n_tex += q.n_tex;
        t.n_store += q.n_store;
    }
    if (st == AGX_OK && (flags & AGX_FBC_UNC_PLAIN)) {
        const uint8_t px[4] = {(uint8_t)rgba, (uint8_t)(rgba >> 8), (uint8_t)(rgba >> 16), (uint8_t)(rgba >> 24)};

        st = agx_fbc_rt_fill(stage + rt_off, rt_bytes, w, h, AGX_FBC_RGBA8, px, AGX_FBC_FILL_PLAIN, 0);
    }
    *tot = t;
    return st;
}
