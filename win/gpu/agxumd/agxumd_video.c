// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_video.c - see agxumd_video.h.  Portable: libc only. */
#include <string.h>
#include <stdlib.h>
#include "agxumd_video.h"
#include "agxumd_scene.h"     /* AGX_DXGI_* */
#include "agxumd_cmd.h"       /* AGX_LAYOUT_* */

static int rgb_format(uint32_t f)
{
    return f == AGX_DXGI_B8G8R8A8_UNORM || f == AGX_DXGI_R8G8B8A8_UNORM || f == AGX_DXGI_B8G8R8X8_UNORM;
}

int agx_vid_input_format(uint32_t dxgi) { return rgb_format(dxgi) || dxgi == AGX_VID_DXGI_NV12; }
int agx_vid_output_format(uint32_t dxgi) { return rgb_format(dxgi); }

static int ycbcr_cs(uint32_t cs)
{
    return cs == AGX_VID_CS_YCBCR_FULL_G22_P709_X601 || cs == AGX_VID_CS_YCBCR_STUDIO_G22_P601 || cs == AGX_VID_CS_YCBCR_FULL_G22_P601 ||
           cs == AGX_VID_CS_YCBCR_STUDIO_G22_P709 || cs == AGX_VID_CS_YCBCR_FULL_G22_P709;
}

int agx_vid_colorspace_ok(uint32_t dxgi, uint32_t cs)
{
    if (dxgi == AGX_VID_DXGI_NV12)
        return ycbcr_cs(cs);
    if (rgb_format(dxgi))
        return cs == AGX_VID_CS_RGB_FULL_G22_P709 || cs == AGX_VID_CS_RGB_STUDIO_G22_P709;
    return 0;
}

int agx_vid_process_supported(uint32_t in_fmt, uint32_t in_cs, uint32_t in_w, uint32_t in_h, uint32_t out_fmt, uint32_t out_cs)
{
    if (!agx_vid_input_format(in_fmt) || !agx_vid_output_format(out_fmt) || !agx_vid_colorspace_ok(in_fmt, in_cs) || !agx_vid_colorspace_ok(out_fmt, out_cs))
        return 0;
    if (in_w == 0 || in_h == 0 || in_w > AGX_VID_MAX_DIM || in_h > AGX_VID_MAX_DIM)
        return 0;
    if (in_fmt == AGX_VID_DXGI_NV12 && ((in_w | in_h) & 1))
        return 0;
    return 1;
}

/* AVD-WDDM.md 2.4 (B2): the CbCr plane after align32(height) luma rows, so a decoder that writes whole macroblock rows (1088 for 1080) never runs into it; the
 * same rule as agx_vdec_nv12_uv_offset / agx_vdec_nv12_bytes (agxumd_vdec.c), which the AVD decode output uses */
uint64_t agx_vid_nv12_uv_offset(uint32_t pitch, uint32_t height)
{
    return (uint64_t)pitch * ((height + 31u) & ~31u);
}

uint64_t agx_vid_nv12_bytes(uint32_t pitch, uint32_t height)
{
    return agx_vid_nv12_uv_offset(pitch, height) + (uint64_t)pitch * (((height + 31u) & ~31u) / 2);
}

static int rect_in(const agx_vid_rect *r, uint32_t w, uint32_t h)
{
    return r->left >= 0 && r->top >= 0 && r->right > r->left && r->bottom > r->top && (uint32_t)r->right <= w && (uint32_t)r->bottom <= h;
}

static int rect_zero(const agx_vid_rect *r) { return !r->left && !r->top && !r->right && !r->bottom; }

int agx_vid_blit_check(const agx_video_blit *b, const char **why)
{
    static const char *const none = "";
    const char *w = none;

    if (!agx_vid_input_format(b->src.format))
        w = "the input format is not B8G8R8A8 / R8G8B8A8 / B8G8R8X8 / NV12";
    else if (!agx_vid_output_format(b->dst.format))
        w = "the output format is not B8G8R8A8 / R8G8B8A8 / B8G8R8X8";
    else if (!agx_vid_colorspace_ok(b->src.format, b->src_cs) || !agx_vid_colorspace_ok(b->dst.format, b->dst_cs))
        w = "a colour space outside the processor's set (RGB full / studio G22 P709; YCbCr 601 / 709 G22)";
    else if (b->src.width == 0 || b->src.height == 0 || b->src.width > AGX_VID_MAX_DIM || b->src.height > AGX_VID_MAX_DIM ||
             b->dst.width == 0 || b->dst.height == 0 || b->dst.width > AGX_VID_MAX_DIM || b->dst.height > AGX_VID_MAX_DIM)
        w = "a surface size outside 1..16384";
    else if (b->src.format == AGX_VID_DXGI_NV12 && ((b->src.width | b->src.height) & 1))
        w = "an NV12 input of odd width or height";
    else if (b->src.format == AGX_VID_DXGI_NV12 && b->src.layout != AGX_LAYOUT_LINEAR)
        w = "an NV12 input that is not linear";
    else if (!rect_in(&b->src_rect, b->src.width, b->src.height))
        w = "the source rectangle is empty or outside the input";
    else if (!rect_in(&b->dst_rect, b->dst.width, b->dst.height))
        w = "the destination rectangle is empty or outside the output";
    else if (!rect_zero(&b->target_rect) && !rect_in(&b->target_rect, b->dst.width, b->dst.height))
        w = "the target rectangle is empty or outside the output";
    if (why)
        *why = w;
    return w == none ? 0 : -1;
}

static uint8_t clamp8(int64_t v)
{
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

void agx_vid_ycbcr_to_rgb(uint32_t cs, int y, int cb, int cr, uint8_t rgb[3])
{
    const int studio = cs == AGX_VID_CS_YCBCR_STUDIO_G22_P601 || cs == AGX_VID_CS_YCBCR_STUDIO_G22_P709;
    const int bt709 = cs == AGX_VID_CS_YCBCR_STUDIO_G22_P709 || cs == AGX_VID_CS_YCBCR_FULL_G22_P709;
    /* 16.16 fixed point: studio expansion 255/219 (Y) and 255/224 (Cb, Cr); BT.601 Kr 0.299 Kb 0.114, BT.709 Kr 0.2126 Kb 0.0722 */
    const int64_t yy = studio ? (int64_t)(y - 16) * 76309 : (int64_t)y * 65536;
    const int64_t u = studio ? (int64_t)(cb - 128) * 74606 : (int64_t)(cb - 128) * 65536;
    const int64_t v = studio ? (int64_t)(cr - 128) * 74606 : (int64_t)(cr - 128) * 65536;
    const int64_t rv = bt709 ? 103206 : 91881, gu = bt709 ? 12276 : 22553, gv = bt709 ? 30679 : 46802, bu = bt709 ? 121609 : 116130;
    const int64_t r = yy + ((rv * v) >> 16), g = yy - ((gu * u) >> 16) - ((gv * v) >> 16), b = yy + ((bu * u) >> 16);

    rgb[0] = clamp8((r + 32768) >> 16);
    rgb[1] = clamp8((g + 32768) >> 16);
    rgb[2] = clamp8((b + 32768) >> 16);
}

/* full-range RGB <-> studio-range RGB (16..235) */
static uint8_t to_studio(uint8_t c) { return (uint8_t)(16 + (((int)c * 56284 + 32768) >> 16)); }
static uint8_t from_studio(uint8_t c) { return clamp8((((int64_t)c - 16) * 76309 + 32768) >> 16); }

/* the source texel at (x, y) as full-range R, G, B, A */
static void fetch(const agx_video_blit *b, const uint8_t *src0, uint32_t src_pitch, const uint8_t *src_uv, uint32_t uv_pitch, uint32_t x, uint32_t y, uint8_t px[4])
{
    if (b->src.format == AGX_VID_DXGI_NV12) {
        const uint8_t *c = src_uv + (size_t)(y / 2) * uv_pitch + (size_t)(x / 2) * 2;

        agx_vid_ycbcr_to_rgb(b->src_cs, src0[(size_t)y * src_pitch + x], c[0], c[1], px);
        px[3] = 255;
        return;
    }
    {
        const uint8_t *s = src0 + (size_t)y * src_pitch + (size_t)x * 4;

        if (b->src.format == AGX_DXGI_R8G8B8A8_UNORM) {
            px[0] = s[0]; px[1] = s[1]; px[2] = s[2]; px[3] = s[3];
        } else {
            px[0] = s[2]; px[1] = s[1]; px[2] = s[0]; px[3] = b->src.format == AGX_DXGI_B8G8R8X8_UNORM ? 255 : s[3];
        }
        if (b->src_cs == AGX_VID_CS_RGB_STUDIO_G22_P709) {
            px[0] = from_studio(px[0]); px[1] = from_studio(px[1]); px[2] = from_studio(px[2]);
        }
    }
}

static void store(const agx_video_blit *b, uint8_t *d, const uint8_t px[4])
{
    uint8_t r = px[0], g = px[1], bl = px[2];

    if (b->dst_cs == AGX_VID_CS_RGB_STUDIO_G22_P709) {
        r = to_studio(r); g = to_studio(g); bl = to_studio(bl);
    }
    if (b->dst.format == AGX_DXGI_R8G8B8A8_UNORM) {
        d[0] = r; d[1] = g; d[2] = bl; d[3] = px[3];
    } else {
        d[0] = bl; d[1] = g; d[2] = r; d[3] = b->dst.format == AGX_DXGI_B8G8R8X8_UNORM ? 255 : px[3];
    }
}

static uint8_t unit8(float f)
{
    return f <= 0.0f ? 0 : f >= 1.0f ? 255 : (uint8_t)(f * 255.0f + 0.5f);
}

int agx_vid_convert(const agx_video_blit *b, const uint8_t *src0, uint32_t src_pitch, const uint8_t *src_uv, uint32_t uv_pitch, uint8_t *dst, uint32_t dst_pitch, const char **why)
{
    agx_vid_rect t = b->target_rect;
    const uint32_t sw = (uint32_t)(b->src_rect.right - b->src_rect.left), sh = (uint32_t)(b->src_rect.bottom - b->src_rect.top);
    const uint32_t dw = (uint32_t)(b->dst_rect.right - b->dst_rect.left), dh = (uint32_t)(b->dst_rect.bottom - b->dst_rect.top);
    uint8_t bg[4];
    int32_t x, y;

    if (agx_vid_blit_check(b, why) != 0)
        return -1;
    if (!src0 || !dst || (b->src.format == AGX_VID_DXGI_NV12 && !src_uv) || dst_pitch < b->dst.width * 4u ||
        src_pitch < (b->src.format == AGX_VID_DXGI_NV12 ? b->src.width : b->src.width * 4u) || (src_uv && uv_pitch < b->src.width)) {
        if (why)
            *why = "a plane or a pitch is missing or below the row bytes";
        return -1;
    }
    if (rect_zero(&t)) {
        t.left = 0; t.top = 0; t.right = (int32_t)b->dst.width; t.bottom = (int32_t)b->dst.height;
    }
    bg[0] = unit8(b->background[0]); bg[1] = unit8(b->background[1]); bg[2] = unit8(b->background[2]);
    bg[3] = b->alpha_opaque ? 255 : unit8(b->background[3]);
    for (y = t.top; y < t.bottom; y++) {
        uint8_t *row = dst + (size_t)y * dst_pitch;

        for (x = t.left; x < t.right; x++) {
            uint8_t px[4];

            if (x >= b->dst_rect.left && x < b->dst_rect.right && y >= b->dst_rect.top && y < b->dst_rect.bottom) {
                /* nearest texel: the centre of the destination pixel mapped into the source rectangle */
                const uint32_t sx = (uint32_t)b->src_rect.left + (uint32_t)(((uint64_t)(x - b->dst_rect.left) * 2 + 1) * sw / ((uint64_t)dw * 2));
                const uint32_t sy = (uint32_t)b->src_rect.top + (uint32_t)(((uint64_t)(y - b->dst_rect.top) * 2 + 1) * sh / ((uint64_t)dh * 2));

                fetch(b, src0, src_pitch, src_uv, uv_pitch, sx, sy, px);
                if (b->alpha_opaque)
                    px[3] = 255;
            } else {
                memcpy(px, bg, 4);
            }
            store(b, row + (size_t)x * 4, px);
        }
    }
    if (why)
        *why = "";
    return 0;
}

/* VIDEO11 C3: NV12 as the processor output (the D3D11 video sub-object only; the D3D12 caps keep RGB-only outputs).  The picture is converted into a temporary full-range
 * B8G8R8A8 image by agx_vid_convert (existing destination NV12 decoded first when the target rectangle does not cover the whole output, so the pixels outside it are kept up to the
 * round trip), then the target region is encoded to Y and 2x2-averaged CbCr in the output colour space (BT.601 / BT.709, studio or full range).  Width and height even. */
int agx_vid_output_format_nv12(uint32_t dxgi) { return dxgi == AGX_VID_DXGI_NV12; }

int agx_vid_convert_nv12(const agx_video_blit *b, const uint8_t *src0, uint32_t src_pitch, const uint8_t *src_uv, uint32_t uv_pitch,
                         uint8_t *dst_y, uint32_t y_pitch, uint8_t *dst_uv, uint32_t uvp, const char **why)
{
    agx_video_blit b2 = *b;
    const uint32_t w = b->dst.width, h = b->dst.height;
    const int studio = b->dst_cs == AGX_VID_CS_YCBCR_STUDIO_G22_P601 || b->dst_cs == AGX_VID_CS_YCBCR_STUDIO_G22_P709;
    const int bt709 = b->dst_cs == AGX_VID_CS_YCBCR_STUDIO_G22_P709 || b->dst_cs == AGX_VID_CS_YCBCR_FULL_G22_P709;
    const double kr = bt709 ? 0.2126 : 0.299, kb = bt709 ? 0.0722 : 0.114, kg = 1.0 - kr - kb;
    agx_vid_rect t = b->target_rect;
    uint8_t *tmp;
    uint32_t x, y;

    if (b->dst.format != AGX_VID_DXGI_NV12 || !dst_y || !dst_uv || (w | h) & 1 || w == 0 || h == 0 || w > AGX_VID_MAX_DIM || h > AGX_VID_MAX_DIM || y_pitch < w || uvp < w ||
        !agx_vid_colorspace_ok(AGX_VID_DXGI_NV12, b->dst_cs)) {
        if (why)
            *why = "an NV12 output of odd / zero size, a missing plane, a pitch below the width or a colour space outside YCbCr 601 / 709";
        return -1;
    }
    if (rect_zero(&t)) {
        t.left = 0; t.top = 0; t.right = (int32_t)w; t.bottom = (int32_t)h;
    }
    if (!rect_in(&t, w, h)) {
        if (why)
            *why = "the target rectangle is empty or outside the output";
        return -1;
    }
    tmp = (uint8_t *)calloc((size_t)w * h, 4);
    if (!tmp) {
        if (why)
            *why = "out of memory";
        return -1;
    }
    if (t.left != 0 || t.top != 0 || (uint32_t)t.right != w || (uint32_t)t.bottom != h) {          /* keep what is outside the target rectangle */
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                const uint8_t *c = dst_uv + (size_t)(y / 2) * uvp + (size_t)(x / 2) * 2;
                uint8_t rgb[3];

                agx_vid_ycbcr_to_rgb(b->dst_cs, dst_y[(size_t)y * y_pitch + x], c[0], c[1], rgb);
                tmp[((size_t)y * w + x) * 4 + 0] = rgb[2]; tmp[((size_t)y * w + x) * 4 + 1] = rgb[1]; tmp[((size_t)y * w + x) * 4 + 2] = rgb[0]; tmp[((size_t)y * w + x) * 4 + 3] = 255;
            }
    }
    b2.dst.format = AGX_DXGI_B8G8R8A8_UNORM;
    b2.dst_cs = AGX_VID_CS_RGB_FULL_G22_P709;
    if (agx_vid_convert(&b2, src0, src_pitch, src_uv, uv_pitch, tmp, w * 4, why) != 0) {
        free(tmp);
        return -1;
    }
    {
        const int32_t x0 = t.left & ~1, y0 = t.top & ~1, x1 = (t.right + 1) & ~1, y1 = (t.bottom + 1) & ~1;
        int32_t xx, yy;

        for (yy = y0; yy < y1; yy += 2)
            for (xx = x0; xx < x1; xx += 2) {
                double cb = 0, cr = 0;
                int dx, dy;

                for (dy = 0; dy < 2; dy++)
                    for (dx = 0; dx < 2; dx++) {
                        const uint8_t *p = tmp + ((size_t)(yy + dy) * w + (size_t)(xx + dx)) * 4;
                        const double r = p[2] / 255.0, g = p[1] / 255.0, bl = p[0] / 255.0, ly = kr * r + kg * g + kb * bl;
                        const double u = (bl - ly) / (2.0 * (1.0 - kb)), v = (r - ly) / (2.0 * (1.0 - kr));
                        const double yv = studio ? 16.0 + 219.0 * ly : 255.0 * ly;

                        dst_y[(size_t)(yy + dy) * y_pitch + (size_t)(xx + dx)] = clamp8((int64_t)(yv + 0.5));
                        cb += u; cr += v;
                    }
                cb /= 4.0; cr /= 4.0;
                dst_uv[(size_t)(yy / 2) * uvp + (size_t)xx] = clamp8((int64_t)((studio ? 128.0 + 224.0 * cb : 128.0 + 255.0 * cb) + 0.5));
                dst_uv[(size_t)(yy / 2) * uvp + (size_t)xx + 1] = clamp8((int64_t)((studio ? 128.0 + 224.0 * cr : 128.0 + 255.0 * cr) + 0.5));
            }
    }
    free(tmp);
    if (why)
        *why = "";
    return 0;
}

/* VIDGPU: see agxumd_video.h.  The mapping is agx_vid_convert's (pixel centre -> source rectangle), the matrices and ranges are agx_vid_ycbcr_to_rgb's and to_studio's in float */
int agx_vid_gpu_params(const agx_video_blit *b, agx_vid_gpu_consts *k, agx_vid_rect *target, const char **why)
{
    static const char *const none = "";
    const char *w = none;
    agx_vid_rect t = b->target_rect;

    {
        const char *cw = NULL;

        if (agx_vid_blit_check(b, &cw) != 0) {
            if (why)
                *why = cw;
            return -1;
        }
    }
    if (b->src.format != AGX_VID_DXGI_NV12)
        w = "the GPU pass serves NV12 inputs";
    else if (!rgb_format(b->dst.format))
        w = "the GPU pass writes B8G8R8A8 / R8G8B8A8 / B8G8R8X8 only";
    else if ((b->src.width | b->src.height) & 1)
        w = "an NV12 input of odd size";
    if (w != none) {
        if (why)
            *why = w;
        return -1;
    }
    if (rect_zero(&t)) {
        t.left = 0; t.top = 0; t.right = (int32_t)b->dst.width; t.bottom = (int32_t)b->dst.height;
    }
    {
        const double sw = (double)(b->src_rect.right - b->src_rect.left), sh = (double)(b->src_rect.bottom - b->src_rect.top);
        const double dw = (double)(b->dst_rect.right - b->dst_rect.left), dh = (double)(b->dst_rect.bottom - b->dst_rect.top);
        const double sx = sw / dw, sy = sh / dh, W = (double)b->src.width, H = (double)b->src.height;
        const int studio = b->src_cs == AGX_VID_CS_YCBCR_STUDIO_G22_P601 || b->src_cs == AGX_VID_CS_YCBCR_STUDIO_G22_P709;
        const int bt709 = b->src_cs == AGX_VID_CS_YCBCR_STUDIO_G22_P709 || b->src_cs == AGX_VID_CS_YCBCR_FULL_G22_P709;
        const int ostudio = b->dst_cs == AGX_VID_CS_RGB_STUDIO_G22_P709;

        memset(k, 0, sizeof *k);
        k->g[0] = (float)(sx / W);  k->g[1] = (float)(sy / H);
        k->g[2] = (float)((b->src_rect.left - b->dst_rect.left * sx) / W);  k->g[3] = (float)((b->src_rect.top - b->dst_rect.top * sy) / H);
        k->g[4] = (float)b->dst_rect.left;  k->g[5] = (float)b->dst_rect.top;  k->g[6] = (float)b->dst_rect.right;  k->g[7] = (float)b->dst_rect.bottom;
        k->g[8] = (float)((b->src_rect.left + 0.5) / W);  k->g[9] = (float)((b->src_rect.top + 0.5) / H);
        k->g[10] = (float)((b->src_rect.right - 0.5) / W);  k->g[11] = (float)((b->src_rect.bottom - 0.5) / H);
        k->c[0] = b->background[0]; k->c[1] = b->background[1]; k->c[2] = b->background[2]; k->c[3] = b->background[3];
        k->c[4] = studio ? 16.0f / 255.0f : 0.0f;  k->c[5] = studio ? 255.0f / 219.0f : 1.0f;  k->c[6] = studio ? 255.0f / 224.0f : 1.0f;  k->c[7] = b->alpha_opaque ? 1.0f : 0.0f;
        k->c[8] = bt709 ? 1.5748f : 1.402f;  k->c[9] = bt709 ? 0.187324f : 0.344136f;  k->c[10] = bt709 ? 0.468124f : 0.714136f;  k->c[11] = bt709 ? 1.8556f : 1.772f;
        k->c[12] = ostudio ? 219.0f / 255.0f : 1.0f;  k->c[13] = ostudio ? 16.0f / 255.0f : 0.0f;
    }
    *target = t;
    if (why)
        *why = none;
    return 0;
}

/* ---- VIDEO11FIX: decoder profile / config answers (see agxumd_video.h) ---- */
static const uint8_t vid_guid_h264_vld_nofgt[16] = {0x68, 0xbe, 0x81, 0x1b, 0xc7, 0xa0, 0xd3, 0x11, 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5};  /* 1b81be68-a0c7-11d3-b984-00c04f2e73c5 */
static const uint8_t vid_guid_noencrypt[16] = {0xd0, 0xbe, 0x81, 0x1b, 0xc7, 0xa0, 0xd3, 0x11, 0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5};     /* 1b81bed0-a0c7-11d3-b984-00c04f2e73c5 */

static const uint8_t vid_guid_hevc_main[16] = {0x1b, 0xd5, 0x11, 0x5b, 0x4c, 0x2f, 0x52, 0x44, 0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0};     /* 5b11d51b-2f4c-4452-bcc3-09f2a1160cc0 */

int agx_vid_dec_is_hevc(const uint8_t guid[16]) { return guid && memcmp(guid, vid_guid_hevc_main, 16) == 0; }
uint32_t agx_vid_dec_profile_count_h(int hevc) { return hevc ? 2u : 1u; }
int agx_vid_dec_profile_h(uint32_t index, uint8_t guid[16], int hevc)
{
    if (!guid || index >= agx_vid_dec_profile_count_h(hevc))
        return -1;
    memcpy(guid, index == 0 ? vid_guid_h264_vld_nofgt : vid_guid_hevc_main, 16);
    return 0;
}
int agx_vid_dec_format_ok_h(const uint8_t guid[16], uint32_t dxgi, int hevc)
{
    return guid && dxgi == AGX_VID_DXGI_NV12 && (memcmp(guid, vid_guid_h264_vld_nofgt, 16) == 0 || (hevc && memcmp(guid, vid_guid_hevc_main, 16) == 0));
}
uint32_t agx_vid_dec_config_count_h(const uint8_t guid[16], uint32_t dxgi, int hevc) { return agx_vid_dec_format_ok_h(guid, dxgi, hevc) ? 1u : 0u; }
int agx_vid_dec_config_h(const uint8_t guid[16], uint32_t dxgi, uint32_t index, agx_vid_dec_cfg *c, int hevc)
{
    if (!c || index >= agx_vid_dec_config_count_h(guid, dxgi, hevc))
        return -1;
    memset(c, 0, sizeof *c);
    memcpy(c->bitstream_enc, vid_guid_noencrypt, 16);
    memcpy(c->mbcontrol_enc, vid_guid_noencrypt, 16);
    memcpy(c->residdiff_enc, vid_guid_noencrypt, 16);
    c->bitstream_raw = agx_vid_dec_is_hevc(guid) ? 1u : 2u;   /* short slice info: DXVA_Slice_HEVC_Short = 1, DXVA_Slice_H264_Short = 2 */
    c->residdiff_accel = 1;
    c->host_inverse_scan = 1;
    c->specific_idct = 2;
    c->min_rt_buffers = 1;
    return 0;
}
uint32_t agx_vid_dec_profile_count(void) { return agx_vid_dec_profile_count_h(0); }
int agx_vid_dec_profile(uint32_t index, uint8_t guid[16]) { return agx_vid_dec_profile_h(index, guid, 0); }
int agx_vid_dec_format_ok(const uint8_t guid[16], uint32_t dxgi) { return agx_vid_dec_format_ok_h(guid, dxgi, 0); }
uint32_t agx_vid_dec_config_count(const uint8_t guid[16], uint32_t dxgi) { return agx_vid_dec_config_count_h(guid, dxgi, 0); }
int agx_vid_dec_config(const uint8_t guid[16], uint32_t dxgi, uint32_t index, agx_vid_dec_cfg *c) { return agx_vid_dec_config_h(guid, dxgi, index, c, 0); }
