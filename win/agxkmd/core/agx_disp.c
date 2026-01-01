// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_disp.h"

#include <string.h>

agx_status agx_disp_timing(struct agx_disp_timing *t, uint32_t w, uint32_t h, uint32_t hz)
{
    if (t == NULL || w == 0 || w > 4095u || h == 0 || h > 4095u || hz == 0 || hz > 240u)
        return AGX_EINVAL;
    t->w = w;
    t->h = h;
    t->htotal = w + AGX_DISP_H_BLANK;
    t->vtotal = h + AGX_DISP_V_BLANK;
    t->hz = hz;
    t->pixel_hz = (uint64_t)t->htotal * t->vtotal * hz;
    t->hsync_hz = t->vtotal * hz;
    t->period_us = (1000000u + hz / 2u) / hz;
    return AGX_OK;
}

/* ---- EDID: a port of openboot/src/edid.c (same bytes; test_disp.c compares the two builders) ---------------------------------------------------------------------------------------- */

static uint32_t edid_mm(uint32_t px, uint32_t milli_ppi)
{
    return milli_ppi ? (uint32_t)(((uint64_t)px * 25400u + milli_ppi / 2u) / milli_ppi) : 0;
}

static uint32_t edid_cm(uint32_t px, uint32_t milli_ppi)
{
    return milli_ppi ? (uint32_t)(((uint64_t)px * 2540u + milli_ppi / 2u) / milli_ppi) : 0;
}

_Bool agx_edid_build(uint8_t out[AGX_EDID_BYTES], uint32_t w, uint32_t h, uint32_t milli_ppi)
{
    static const uint8_t head[38] = {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x3c, 0x54, /* manufacturer "OBT" */
        0x56, 0x34,                                                 /* product 0x3456 */
        0, 0, 0, 0,                                                 /* serial */
        0x00, 0x24,                                                 /* week 0, year 2026 */
        0x01, 0x04,                                                 /* EDID 1.4 */
        0xa5,                                                       /* digital, 8 bpc, DisplayPort */
        0, 0,                                                       /* size in cm, patched below */
        0x78,                                                       /* gamma 2.2 */
        0x06,                                                       /* sRGB, the preferred timing is native */
        0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54, /* sRGB chromaticity */
        0x00, 0x00, 0x00,                                           /* no established timings */
    };
    static const uint8_t name[18] = {0x00, 0x00, 0x00, 0xfc, 0x00, 'O', 'p', 'e', 'n', 'B', 'o', 'o', 't', 0x0a, 0x20, 0x20, 0x20, 0x20};
    uint8_t b[AGX_EDID_BYTES];
    uint32_t wmm, hmm, wcm, hcm, clock, sum = 0, i;
    uint64_t pix;
    uint8_t *d;

    if (out == NULL || w == 0 || w > 4095u || h == 0 || h > 4095u || milli_ppi == 0)
        return 0;
    wmm = edid_mm(w, milli_ppi);
    hmm = edid_mm(h, milli_ppi);
    wcm = edid_cm(w, milli_ppi);
    hcm = edid_cm(h, milli_ppi);
    if (wmm == 0 || wmm > 4095u || hmm == 0 || hmm > 4095u || wcm > 255u || hcm > 255u)
        return 0;
    pix = (uint64_t)(w + AGX_DISP_H_BLANK) * (h + AGX_DISP_V_BLANK) * AGX_DISP_HZ;
    clock = (uint32_t)((pix + 5000u) / 10000u); /* 10 kHz units */
    if (clock == 0 || clock > 65535u)
        return 0;
    memset(b, 0, sizeof b);
    memcpy(b, head, sizeof head);
    b[21] = (uint8_t)wcm;
    b[22] = (uint8_t)hcm;
    for (i = 38; i < 54; i++)
        b[i] = 0x01; /* standard timings: unused */
    d = &b[54];      /* DTD 1 */
    d[0] = (uint8_t)clock;
    d[1] = (uint8_t)(clock >> 8);
    d[2] = (uint8_t)w;
    d[3] = (uint8_t)AGX_DISP_H_BLANK;
    d[4] = (uint8_t)(((w >> 8) << 4) | (AGX_DISP_H_BLANK >> 8));
    d[5] = (uint8_t)h;
    d[6] = (uint8_t)AGX_DISP_V_BLANK;
    d[7] = (uint8_t)(((h >> 8) << 4) | (AGX_DISP_V_BLANK >> 8));
    d[8] = (uint8_t)AGX_DISP_H_FRONT;
    d[9] = (uint8_t)AGX_DISP_H_SYNC;
    d[10] = (uint8_t)(((AGX_DISP_V_FRONT & 0xfu) << 4) | (AGX_DISP_V_SYNC & 0xfu));
    d[11] = 0;
    d[12] = (uint8_t)wmm;
    d[13] = (uint8_t)hmm;
    d[14] = (uint8_t)(((wmm >> 8) << 4) | (hmm >> 8));
    d[17] = 0x1a; /* digital separate sync, +HSync, -VSync */
    memcpy(&b[72], name, sizeof name);
    b[93] = 0x10;  /* descriptor 3: dummy */
    b[111] = 0x10; /* descriptor 4: dummy */
    for (i = 0; i < 127u; i++)
        sum += b[i];
    b[127] = (uint8_t)(0u - sum);
    memcpy(out, b, sizeof b);
    return 1;
}

/* ---- scan-out ------------------------------------------------------------------------------------------------------------------------------------------------------------------------ */

/* the stored byte order of an AGX format that can go to the B G R X buffer: fbc format, R/B swizzle; -1 for every other format */
static int disp_fmt(uint32_t agx_fmt, unsigned *fbc, _Bool *swiz)
{
    switch (agx_fmt) {
    case AGX_FMT_BGRA8_UNORM:
    case AGX_FMT_BGRA8_SRGB:
    case AGX_FMT_BGRX8_UNORM: *fbc = AGX_FBC_BGRA8; *swiz = 0; return 0;
    case AGX_FMT_RGBA8_UNORM: *fbc = AGX_FBC_RGBA8; *swiz = 1; return 0;
    case AGX_FMT_RGBA8_SRGB: *fbc = AGX_FBC_SRGBA8; *swiz = 1; return 0;
    default: return -1;
    }
}

agx_status agx_disp_plan_make(struct agx_disp_plan *p, const struct agx_m2_alloc *d, uint64_t alloc_bytes, uint32_t mode_w, uint32_t mode_h, const char **why)
{
    unsigned fbc = 0;
    _Bool swiz = 0;
    const char *w = "";

    if (why)
        *why = "";
    if (p == NULL || d == NULL)
        return AGX_EINVAL;
    memset(p, 0, sizeof *p);
    if (d->kind != AGX_ALLOC_KIND_TARGET || d->width == 0 || d->height == 0) {
        w = "not a 2-D target";
        goto refuse;
    }
    if (disp_fmt(d->format, &fbc, &swiz) != 0) {
        w = "format is not RGBA8 / BGRA8 / BGRX8";
        goto refuse;
    }
    if (mode_w == 0 || mode_h == 0) {
        w = "no mode";
        goto refuse;
    }
    p->sw = d->width;
    p->sh = d->height;
    p->cw = d->width < mode_w ? d->width : mode_w;
    p->ch = d->height < mode_h ? d->height : mode_h;
    p->swiz_rb = swiz;
    if (d->layout == AGX_LAYOUT_COMPRESSED) {
        if (agx_fbc_layout(&p->s, d->width, d->height, fbc, 1, 1) != AGX_OK) {
            w = "no compressed layout for this extent";
            goto refuse;
        }
        p->how = AGX_DISP_COPY_DECODE;
        p->span = (uint64_t)p->s.data_bytes + p->s.tag_bytes;
        p->staging = (uint64_t)d->width * d->height * 4u;
    } else if (d->layout == AGX_LAYOUT_LINEAR) {
        p->how = AGX_DISP_COPY_ROWS;
        p->src_pitch = d->pitch_bytes ? d->pitch_bytes : d->width * 4u;
        if ((uint64_t)p->src_pitch < (uint64_t)d->width * 4u) {
            w = "pitch below one row";
            goto refuse;
        }
        p->span = (uint64_t)p->src_pitch * (d->height - 1u) + (uint64_t)d->width * 4u;
    } else {
        w = "unknown layout";
        goto refuse;
    }
    if (p->span > alloc_bytes) {
        w = "the layout is larger than the allocation";
        goto refuse;
    }
    return AGX_OK;
refuse:
    memset(p, 0, sizeof *p);
    if (why)
        *why = w;
    return AGX_EINVAL;
}

static void disp_row(uint8_t *dst, const uint8_t *src, uint32_t px, _Bool swiz)
{
    uint32_t i, v;

    if (!swiz) {
        memcpy(dst, src, (size_t)px * 4u);
        return;
    }
    for (i = 0; i < px; i++) {
        memcpy(&v, src + (size_t)i * 4u, 4);
        v = (v & 0xff00ff00u) | ((v >> 16) & 0xffu) | ((v & 0xffu) << 16);
        memcpy(dst + (size_t)i * 4u, &v, 4);
    }
}

agx_status agx_disp_scanout(const struct agx_disp_plan *p, const uint8_t *src, uint64_t src_len, uint8_t *dst, uint32_t dst_pitch, uint8_t *staging, uint64_t staging_len,
                            struct agx_fbc_stats *st)
{
    const uint8_t *rows;
    uint32_t pitch, y;

    if (st)
        memset(st, 0, sizeof *st);
    if (p == NULL || src == NULL || dst == NULL || (p->how != AGX_DISP_COPY_ROWS && p->how != AGX_DISP_COPY_DECODE) || src_len < p->span || p->cw == 0 || p->ch == 0 ||
        (uint64_t)dst_pitch < (uint64_t)p->cw * 4u)
        return AGX_EINVAL;
    if (p->how == AGX_DISP_COPY_DECODE) {
        if (staging == NULL || staging_len < p->staging)
            return AGX_EINVAL;
        if (agx_fbc_decode(&p->s, src, p->s.data_bytes, src + p->s.data_bytes, p->s.tag_bytes, staging, (size_t)p->staging, st) != AGX_OK)
            return AGX_EINVAL;
        rows = staging;
        pitch = p->sw * 4u;
    } else {
        rows = src;
        pitch = p->src_pitch;
    }
    for (y = 0; y < p->ch; y++)
        disp_row(dst + (size_t)y * dst_pitch, rows + (size_t)y * pitch, p->cw, p->swiz_rb);
    return AGX_OK;
}

/* the UMD's rule (agxumd_gen1.h agx_gen1_rt_compressed): a rendered target is compressed from 16x16 up, plain twiddled below */
static unsigned blt_compressed(uint32_t w, uint32_t h)
{
    return w >= 16u && h >= 16u;
}

agx_status agx_disp_blt_plan(struct agx_disp_blt *b, const struct agx_m2_alloc *sd, const struct agx_m2_alloc *dd, uint64_t src_alloc_bytes, const char **why)
{
    unsigned sfbc = 0, dfbc = 0;
    _Bool sswiz = 0, dswiz = 0;
    const char *w = "";

    if (why)
        *why = "";
    if (b == NULL || sd == NULL || dd == NULL)
        return AGX_EINVAL;
    memset(b, 0, sizeof *b);
    if (sd->kind != AGX_ALLOC_KIND_TARGET || sd->layout != AGX_LAYOUT_COMPRESSED || sd->width == 0 || sd->height == 0) {
        w = "compressed source is not a 2-D compressed target";
        goto refuse;
    }
    if (disp_fmt(sd->format, &sfbc, &sswiz) != 0) {
        w = "compressed source format is not RGBA8 / BGRA8 / BGRX8";
        goto refuse;
    }
    if (dd->kind != AGX_ALLOC_KIND_TARGET || dd->layout != AGX_LAYOUT_LINEAR || dd->width == 0 || dd->height == 0 || disp_fmt(dd->format, &dfbc, &dswiz) != 0) {
        w = "destination is not a linear RGBA8 / BGRA8 / BGRX8 target";
        goto refuse;
    }
    if (agx_fbc_layout(&b->s, sd->width, sd->height, sfbc, 1, blt_compressed(sd->width, sd->height)) != AGX_OK) {
        w = "no compressed layout for this extent";
        goto refuse;
    }
    b->sw = sd->width;
    b->cw = sd->width < dd->width ? sd->width : dd->width;
    b->ch = sd->height < dd->height ? sd->height : dd->height;
    b->swiz_rb = sswiz != dswiz;
    b->span = (uint64_t)b->s.data_bytes + b->s.tag_bytes;
    b->band_bytes = (uint64_t)sd->width * 16u * 4u;
    if (b->span > src_alloc_bytes) {
        w = "the compressed layout is larger than the allocation";
        goto refuse;
    }
    if (b->band_bytes > AGX_DISP_BLT_BAND_MAX) {
        w = "band scratch above the bound";
        goto refuse;
    }
    return AGX_OK;
refuse:
    memset(b, 0, sizeof *b);
    if (why)
        *why = w;
    return AGX_EINVAL;
}

agx_status agx_disp_blt_decode(const struct agx_disp_blt *b, const uint8_t *src, uint64_t src_len, uint8_t *dst, uint32_t dst_pitch, const struct agx_fb_rect *rects, unsigned n,
                               uint8_t *band, uint64_t band_len, struct agx_fbc_stats *st)
{
    struct agx_fbc_stats z;
    int32_t y_lo, y_hi;
    unsigned i;

    if (st)
        memset(st, 0, sizeof *st);
    memset(&z, 0, sizeof z);
    if (b == NULL || src == NULL || dst == NULL || band == NULL || rects == NULL || n == 0 || b->cw == 0 || src_len < b->span || band_len < b->band_bytes || (uint64_t)dst_pitch < (uint64_t)b->cw * 4u)
        return AGX_EINVAL;
    y_lo = (int32_t)b->ch;
    y_hi = 0;
    for (i = 0; i < n; i++) {
        const struct agx_fb_rect *r = &rects[i];

        if (r->left < 0 || r->top < 0 || r->right <= r->left || r->bottom <= r->top || (uint32_t)r->right > b->cw || (uint32_t)r->bottom > b->ch)
            return AGX_EINVAL;
        if (r->top < y_lo)
            y_lo = r->top;
        if (r->bottom > y_hi)
            y_hi = r->bottom;
    }
    for (uint32_t ty = (uint32_t)y_lo / 16u; ty * 16u < (uint32_t)y_hi; ty++) {
        int32_t b0 = (int32_t)(ty * 16u), b1 = b0 + 16;

        if (agx_fbc_decode_band(&b->s, src, b->s.data_bytes, src + b->s.data_bytes, b->s.tag_bytes, ty, band, (size_t)band_len, &z) != AGX_OK)
            return AGX_EINVAL;
        for (i = 0; i < n; i++) {
            const struct agx_fb_rect *r = &rects[i];
            int32_t y = r->top > b0 ? r->top : b0, ye = r->bottom < b1 ? r->bottom : b1;

            for (; y < ye; y++)
                disp_row(dst + (size_t)y * dst_pitch + (size_t)r->left * 4u, band + ((size_t)(y - b0) * b->sw + (size_t)r->left) * 4u, (uint32_t)(r->right - r->left), b->swiz_rb);
        }
    }
    if (st)
        *st = z;
    return AGX_OK;
}

void agx_disp_scanline(uint64_t now_us, uint64_t vsync_us, const struct agx_disp_timing *t, uint32_t *line, _Bool *vblank)
{
    uint64_t e;
    uint32_t l = 0;

    if (t != NULL && t->period_us != 0 && t->vtotal != 0) {
        e = now_us >= vsync_us ? (now_us - vsync_us) % t->period_us : 0;
        l = (uint32_t)(((uint64_t)t->h + e * t->vtotal / t->period_us) % t->vtotal); /* the simulated vsync is the start of the vertical blank (line h) */
    }
    if (line)
        *line = l;
    if (vblank)
        *vblank = (t != NULL && t->period_us != 0) ? l >= t->h : 0;
}

/* ---- copy pacing (DISPLAY.md 8, 048) ---- */

static uint32_t pace_period(uint32_t hz)
{
    return (1000000u + hz / 2u) / hz;
}

void agx_disp_pace_init(struct agx_disp_pace *p, uint32_t asked_hz, uint32_t max_hz)
{
    uint32_t hz = asked_hz ? asked_hz : AGX_DISP_COPY_DEFAULT_HZ;

    if (max_hz == 0)
        max_hz = AGX_DISP_HZ;
    if (hz > max_hz)
        hz = max_hz;
    p->hz = hz;
    p->asked_hz = hz;
    p->period_us = pace_period(hz);
    p->next_ok_us = 0;
    p->slow = 0;
    p->max_us = 0;
}

_Bool agx_disp_pace_due(const struct agx_disp_pace *p, uint64_t now_us)
{
    return now_us >= p->next_ok_us;
}

_Bool agx_disp_pace_done(struct agx_disp_pace *p, uint64_t start_us, uint64_t end_us)
{
    uint64_t dur = end_us > start_us ? end_us - start_us : 0, a, b;
    _Bool dropped = 0;

    if (dur > p->max_us)
        p->max_us = dur;
    if (dur > AGX_DISP_COPY_SLOW_US) {
        p->slow++;
        if (p->hz > AGX_DISP_COPY_SAFE_HZ) {
            p->hz = AGX_DISP_COPY_SAFE_HZ;
            p->period_us = pace_period(p->hz);
            dropped = 1;
        }
    }
    a = start_us + p->period_us; /* at most hz starts a second */
    b = end_us + dur;            /* at least as long idle as busy */
    p->next_ok_us = a > b ? a : b;
    return dropped;
}

/* ---- DISPLAY.md 8 (055): the panel-path probe ---- */

static const uint32_t k_bars[AGX_DISP_BARS] = {
    0xffffffffu, /* white */
    0xff00ffffu, /* yellow (R + G) */
    0xffffff00u, /* cyan (G + B) */
    0xff00ff00u, /* green */
    0xffff00ffu, /* magenta (R + B) */
    0xffff0000u, /* red */
    0xff0000ffu, /* blue */
    0xff000000u, /* black */
};

uint32_t agx_disp_bar_pixel(uint32_t x, uint32_t w)
{
    uint32_t bw = w / AGX_DISP_BARS, i;

    if (bw == 0)
        return k_bars[0];
    i = x / bw;
    return k_bars[i < AGX_DISP_BARS ? i : AGX_DISP_BARS - 1];
}

agx_status agx_disp_bars(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h)
{
    if (fb == NULL || w == 0 || h == 0 || (uint64_t)pitch < (uint64_t)w * 4u)
        return AGX_EINVAL;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t *row = (uint32_t *)(void *)(fb + (uint64_t)y * pitch);

        for (uint32_t x = 0; x < w; x++)
            row[x] = agx_disp_bar_pixel(x, w);
    }
    return AGX_OK;
}

void agx_disp_sample(const uint8_t *p, uint32_t pitch, uint32_t w, uint32_t h, struct agx_disp_sample *out)
{
    out->sum = out->nonzero = out->n = 0;
    if (p == NULL || w == 0 || h == 0 || (uint64_t)pitch < (uint64_t)w * 4u)
        return;
    for (uint32_t i = 0; i < AGX_DISP_SAMPLE_ROWS; i++) {
        const uint32_t y = h == 1 ? 0 : (uint32_t)((uint64_t)i * (h - 1) / (AGX_DISP_SAMPLE_ROWS - 1));
        const volatile uint32_t *row = (const volatile uint32_t *)(const void *)(p + (uint64_t)y * pitch); /* the scan-out buffer is write-combined: read it once per pixel */

        for (uint32_t x = 0; x < w; x++) {
            const uint32_t v = row[x] & 0x00ffffffu;

            out->sum += v;
            out->nonzero += v != 0;
            out->n++;
        }
    }
}

void agx_disp_msz_slot(const uint16_t *msz, size_t n, unsigned idx, size_t *off, size_t *len)
{
    size_t i = 0, start = 0;
    unsigned k = 0;

    *off = 0;
    *len = 0;
    if (!msz)
        return;
    for (;;) {
        if (i >= n || msz[i] == 0) {
            if (k == idx) {
                if (start < n || i > start) {
                    *off = start;
                    *len = i - start;
                }
                return;
            }
            if (i >= n)
                return;
            k++;
            start = i + 1;
        }
        i++;
    }
}

_Bool agx_disp_dx11_on12(const uint16_t *msz, size_t n)
{
    size_t off, len;

    agx_disp_msz_slot(msz, n, AGX_UMD_SLOT_DX11, &off, &len);
    return len == 0 || (len == 2 && msz[off] == '<' && msz[off + 1] == '>');
}

_Bool agx_disp_dwm_fl_probe(const uint16_t *msz, size_t n)
{
    size_t off, len;

    agx_disp_msz_slot(msz, n, AGX_UMD_SLOT_DX10, &off, &len);
    return !(len == 0 || (len == 2 && msz[off] == '<' && msz[off + 1] == '>'));
}

void agx_disp_describe_target(struct agx_disp_describe *o, const struct agx_m2_alloc *d, _Bool disp_on, uint32_t mode_hz)
{
    o->width = d->width;
    o->height = d->height;
    o->fmt = (d->format == AGX_FMT_BGRA8_UNORM || d->format == AGX_FMT_BGRA8_SRGB) ? AGX_D3DFMT_A8R8G8B8 : d->format == AGX_FMT_BGRX8_UNORM ? AGX_D3DFMT_X8R8G8B8 : AGX_D3DFMT_A8B8G8R8;
    o->ms_count = 0;
    o->ms_quality = 0;
    o->rr_num = disp_on && mode_hz != 0 ? mode_hz : 0;
    o->rr_den = disp_on && mode_hz != 0 ? 1 : 0;
    o->pdfa = 0;
}

void agx_disp_present_entry(const void *list, _Bool gpuva, unsigned index, struct agx_disp_present_ent *e)
{
    const uint8_t *b;
    uint64_t h = 0, va = 0, pa = 0;
    uint32_t w = 0;
    uint16_t s16 = 0;

    memset(e, 0, sizeof *e);
    if (list == NULL)
        return;
    b = (const uint8_t *)list + (size_t)index * (gpuva ? AGX_PRESENT_INFO_STRIDE : AGX_PRESENT_LIST_STRIDE);
    memcpy(&h, b, sizeof h);
    if (gpuva) {
        memcpy(&va, b + 8, sizeof va);
        memcpy(&pa, b + 0x10, sizeof pa);
        memcpy(&s16, b + 0x18, sizeof s16);
        e->seg = s16;
        e->va = va;
    } else {
        memcpy(&w, b + 8, sizeof w);
        memcpy(&pa, b + 0x10, sizeof pa);
        e->seg = (w >> 1) & 0x1fu;
    }
    e->hdev = (const void *)(uintptr_t)h;
    e->pa = pa;
    e->pa_known = pa != ~0ull;
}

enum agx_disp_present_act agx_disp_present_plan(_Bool blt, _Bool flip, _Bool has_list, _Bool src_desc, _Bool src_target, _Bool dst_desc, _Bool src_pa, _Bool dst_pa, const char **why)
{
    *why = NULL;
    if (flip) {
        if (!has_list)
            *why = "a flip without an allocation list";
        else if (!src_desc)
            *why = "a flip whose source has no description (no agx_alloc_priv)";
        else if (!src_target)
            *why = "a flip whose source is not a 2-D target";
        return *why != NULL ? AGX_PRESENT_ACT_REFUSE : AGX_PRESENT_ACT_FLIP;
    }
    if (!blt) {
        *why = "not a blt";
        return AGX_PRESENT_ACT_SKIP;
    }
    if (!has_list)
        *why = "a blt without an allocation list";
    else if (!src_desc || !dst_desc)
        *why = "an allocation without description";
    else if (!src_pa || !dst_pa)
        *why = "no physical address in the list";
    return *why != NULL ? AGX_PRESENT_ACT_SKIP : AGX_PRESENT_ACT_BLT;
}

agx_status agx_disp_mpo3_pick(const struct agx_mpo3_plane *const *p, uint32_t n, uint32_t max_planes, struct agx_mpo3_pick *out, const char **why)
{
    _Bool have0 = 0;

    memset(out, 0, sizeof *out);
    out->kind = AGX_MPO3_NONE;
    *why = "";
    if (max_planes == 0)
        max_planes = 1;
    if (n > max_planes + 8u) {
        *why = "more planes than the adapter has";
        return AGX_EINVAL;
    }
    for (uint32_t i = 0; i < n; i++) {
        const struct agx_mpo3_plane *q = p[i];

        if (q == NULL) {
            *why = "a NULL plane";
            return AGX_EINVAL;
        }
        if (q->layer != 0) {
            if (q->enabled) {
                *why = q->layer >= max_planes ? "an enabled plane above MaxOverlayPlanes" : "an enabled overlay plane (no hardware overlays)";
                return AGX_EINVAL;
            }
            continue; /* a disabled plane we never had: nothing to do */
        }
        if (have0) {
            *why = "layer 0 twice";
            return AGX_EINVAL;
        }
        have0 = 1;
        out->idx = i;
        out->pid = q->pid;
        out->in_flags = q->in_flags;
        if (q->enabled && q->h != NULL) {
            out->kind = AGX_MPO3_FLIP;
            out->h = q->h;
            out->seg = q->seg;
            out->addr = q->addr;
        } else
            out->kind = AGX_MPO3_NULL;
    }
    if (out->kind == AGX_MPO3_NONE) {
        out->pid = 0;
        out->in_flags = 0;
    }
    return AGX_OK;
}
