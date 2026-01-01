// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_fmt.c - see agxumd_fmt.h.  The table is the DXGI specification's (DXGI_FORMAT values 1..115); 66 (R1_UNORM) and 100..114 / 130..132 (video / planar) have no record. */
#include <string.h>
#include "agxumd_fmt.h"

#define C  AGX_FMTC_COLOUR
#define D  AGX_FMTC_DEPTH
#define DS AGX_FMTC_DEPTH_STENCIL
#define B  AGX_FMTC_BLOCK
#define P(k, n) AGX_FMTP_##k, n
#define NP AGX_FMTP_NONE, 0

/* dxgi, name, bytes, bw, bh, class, has_alpha, typeless, pack kind, pack channels, bgr, family */
static const agx_fmt fmts[] = {
    { 1,  "R32G32B32A32_TYPELESS", 16, 1, 1, C, 1, 1, NP, 0, 1 },
    { 2,  "R32G32B32A32_FLOAT", 16, 1, 1, C, 1, 0, P(FLOAT32, 4), 0, 1 },
    { 3,  "R32G32B32A32_UINT", 16, 1, 1, C, 1, 0, P(UINT32, 4), 0, 1 },
    { 4,  "R32G32B32A32_SINT", 16, 1, 1, C, 1, 0, NP, 0, 1 },
    { 5,  "R32G32B32_TYPELESS", 12, 1, 1, C, 0, 1, NP, 0, 5 },
    { 6,  "R32G32B32_FLOAT", 12, 1, 1, C, 0, 0, P(FLOAT32, 3), 0, 5 },
    { 7,  "R32G32B32_UINT", 12, 1, 1, C, 0, 0, P(UINT32, 3), 0, 5 },
    { 8,  "R32G32B32_SINT", 12, 1, 1, C, 0, 0, NP, 0, 5 },
    { 9,  "R16G16B16A16_TYPELESS", 8, 1, 1, C, 1, 1, NP, 0, 9 },
    { 10, "R16G16B16A16_FLOAT", 8, 1, 1, C, 1, 0, P(FLOAT16, 4), 0, 9 },
    { 11, "R16G16B16A16_UNORM", 8, 1, 1, C, 1, 0, NP, 0, 9 },
    { 12, "R16G16B16A16_UINT", 8, 1, 1, C, 1, 0, P(UINT16, 4), 0, 9 },
    { 13, "R16G16B16A16_SNORM", 8, 1, 1, C, 1, 0, NP, 0, 9 },
    { 14, "R16G16B16A16_SINT", 8, 1, 1, C, 1, 0, NP, 0, 9 },
    { 15, "R32G32_TYPELESS", 8, 1, 1, C, 0, 1, NP, 0, 15 },
    { 16, "R32G32_FLOAT", 8, 1, 1, C, 0, 0, P(FLOAT32, 2), 0, 15 },
    { 17, "R32G32_UINT", 8, 1, 1, C, 0, 0, P(UINT32, 2), 0, 15 },
    { 18, "R32G32_SINT", 8, 1, 1, C, 0, 0, NP, 0, 15 },
    { 19, "R32G8X24_TYPELESS", 8, 1, 1, DS, 0, 1, NP, 0, 19 },
    { 20, "D32_FLOAT_S8X24_UINT", 8, 1, 1, DS, 0, 0, NP, 0, 19 },
    { 21, "R32_FLOAT_X8X24_TYPELESS", 8, 1, 1, DS, 0, 0, NP, 0, 19 },
    { 22, "X32_TYPELESS_G8X24_UINT", 8, 1, 1, DS, 0, 0, NP, 0, 19 },
    { 23, "R10G10B10A2_TYPELESS", 4, 1, 1, C, 1, 1, NP, 0, 23 },
    { 24, "R10G10B10A2_UNORM", 4, 1, 1, C, 1, 0, NP, 0, 23 },
    { 25, "R10G10B10A2_UINT", 4, 1, 1, C, 1, 0, NP, 0, 23 },
    { 26, "R11G11B10_FLOAT", 4, 1, 1, C, 0, 0, NP, 0, 26 },
    { 27, "R8G8B8A8_TYPELESS", 4, 1, 1, C, 1, 1, NP, 0, 27 },
    { 28, "R8G8B8A8_UNORM", 4, 1, 1, C, 1, 0, P(UNORM8, 4), 0, 27 },
    { 29, "R8G8B8A8_UNORM_SRGB", 4, 1, 1, C, 1, 0, NP, 0, 27 },
    { 30, "R8G8B8A8_UINT", 4, 1, 1, C, 1, 0, P(UINT8, 4), 0, 27 },
    { 31, "R8G8B8A8_SNORM", 4, 1, 1, C, 1, 0, NP, 0, 27 },
    { 32, "R8G8B8A8_SINT", 4, 1, 1, C, 1, 0, NP, 0, 27 },
    { 33, "R16G16_TYPELESS", 4, 1, 1, C, 0, 1, NP, 0, 33 },
    { 34, "R16G16_FLOAT", 4, 1, 1, C, 0, 0, P(FLOAT16, 2), 0, 33 },
    { 35, "R16G16_UNORM", 4, 1, 1, C, 0, 0, NP, 0, 33 },
    { 36, "R16G16_UINT", 4, 1, 1, C, 0, 0, P(UINT16, 2), 0, 33 },
    { 37, "R16G16_SNORM", 4, 1, 1, C, 0, 0, NP, 0, 33 },
    { 38, "R16G16_SINT", 4, 1, 1, C, 0, 0, NP, 0, 33 },
    { 39, "R32_TYPELESS", 4, 1, 1, C, 0, 1, NP, 0, 39 },
    { 40, "D32_FLOAT", 4, 1, 1, D, 0, 0, NP, 0, 39 },
    { 41, "R32_FLOAT", 4, 1, 1, C, 0, 0, P(FLOAT32, 1), 0, 39 },
    { 42, "R32_UINT", 4, 1, 1, C, 0, 0, P(UINT32, 1), 0, 39 },
    { 43, "R32_SINT", 4, 1, 1, C, 0, 0, NP, 0, 39 },
    { 44, "R24G8_TYPELESS", 4, 1, 1, DS, 0, 1, NP, 0, 44 },
    { 45, "D24_UNORM_S8_UINT", 4, 1, 1, DS, 0, 0, NP, 0, 44 },
    { 46, "R24_UNORM_X8_TYPELESS", 4, 1, 1, DS, 0, 0, NP, 0, 44 },
    { 47, "X24_TYPELESS_G8_UINT", 4, 1, 1, DS, 0, 0, NP, 0, 44 },
    { 48, "R8G8_TYPELESS", 2, 1, 1, C, 0, 1, NP, 0, 48 },
    { 49, "R8G8_UNORM", 2, 1, 1, C, 0, 0, P(UNORM8, 2), 0, 48 },
    { 50, "R8G8_UINT", 2, 1, 1, C, 0, 0, P(UINT8, 2), 0, 48 },
    { 51, "R8G8_SNORM", 2, 1, 1, C, 0, 0, NP, 0, 48 },
    { 52, "R8G8_SINT", 2, 1, 1, C, 0, 0, NP, 0, 48 },
    { 53, "R16_TYPELESS", 2, 1, 1, C, 0, 1, NP, 0, 53 },
    { 54, "R16_FLOAT", 2, 1, 1, C, 0, 0, P(FLOAT16, 1), 0, 53 },
    { 55, "D16_UNORM", 2, 1, 1, D, 0, 0, NP, 0, 53 },
    { 56, "R16_UNORM", 2, 1, 1, C, 0, 0, NP, 0, 53 },
    { 57, "R16_UINT", 2, 1, 1, C, 0, 0, P(UINT16, 1), 0, 53 },
    { 58, "R16_SNORM", 2, 1, 1, C, 0, 0, NP, 0, 53 },
    { 59, "R16_SINT", 2, 1, 1, C, 0, 0, NP, 0, 53 },
    { 60, "R8_TYPELESS", 1, 1, 1, C, 0, 1, NP, 0, 60 },
    { 61, "R8_UNORM", 1, 1, 1, C, 0, 0, P(UNORM8, 1), 0, 60 },
    { 62, "R8_UINT", 1, 1, 1, C, 0, 0, P(UINT8, 1), 0, 60 },
    { 63, "R8_SNORM", 1, 1, 1, C, 0, 0, NP, 0, 60 },
    { 64, "R8_SINT", 1, 1, 1, C, 0, 0, NP, 0, 60 },
    { 65, "A8_UNORM", 1, 1, 1, C, 1, 0, NP, 0, 65 },
    { 67, "R9G9B9E5_SHAREDEXP", 4, 1, 1, C, 0, 0, NP, 0, 67 },
    { 68, "R8G8_B8G8_UNORM", 4, 2, 1, C, 0, 0, NP, 0, 68 },
    { 69, "G8R8_G8B8_UNORM", 4, 2, 1, C, 0, 0, NP, 0, 69 },
    { 70, "BC1_TYPELESS", 8, 4, 4, B, 1, 1, NP, 0, 70 },
    { 71, "BC1_UNORM", 8, 4, 4, B, 1, 0, NP, 0, 70 },
    { 72, "BC1_UNORM_SRGB", 8, 4, 4, B, 1, 0, NP, 0, 70 },
    { 73, "BC2_TYPELESS", 16, 4, 4, B, 1, 1, NP, 0, 73 },
    { 74, "BC2_UNORM", 16, 4, 4, B, 1, 0, NP, 0, 73 },
    { 75, "BC2_UNORM_SRGB", 16, 4, 4, B, 1, 0, NP, 0, 73 },
    { 76, "BC3_TYPELESS", 16, 4, 4, B, 1, 1, NP, 0, 76 },
    { 77, "BC3_UNORM", 16, 4, 4, B, 1, 0, NP, 0, 76 },
    { 78, "BC3_UNORM_SRGB", 16, 4, 4, B, 1, 0, NP, 0, 76 },
    { 79, "BC4_TYPELESS", 8, 4, 4, B, 0, 1, NP, 0, 79 },
    { 80, "BC4_UNORM", 8, 4, 4, B, 0, 0, NP, 0, 79 },
    { 81, "BC4_SNORM", 8, 4, 4, B, 0, 0, NP, 0, 79 },
    { 82, "BC5_TYPELESS", 16, 4, 4, B, 0, 1, NP, 0, 82 },
    { 83, "BC5_UNORM", 16, 4, 4, B, 0, 0, NP, 0, 82 },
    { 84, "BC5_SNORM", 16, 4, 4, B, 0, 0, NP, 0, 82 },
    { 85, "B5G6R5_UNORM", 2, 1, 1, C, 0, 0, NP, 0, 85 },
    { 86, "B5G5R5A1_UNORM", 2, 1, 1, C, 1, 0, NP, 0, 86 },
    { 87, "B8G8R8A8_UNORM", 4, 1, 1, C, 1, 0, P(UNORM8, 4), 1, 90 },
    { 88, "B8G8R8X8_UNORM", 4, 1, 1, C, 0, 0, P(UNORM8, 4), 1, 92 },
    { 89, "R10G10B10_XR_BIAS_A2_UNORM", 4, 1, 1, C, 1, 0, NP, 0, 89 },
    { 90, "B8G8R8A8_TYPELESS", 4, 1, 1, C, 1, 1, NP, 0, 90 },
    { 91, "B8G8R8A8_UNORM_SRGB", 4, 1, 1, C, 1, 0, NP, 0, 90 },
    { 92, "B8G8R8X8_TYPELESS", 4, 1, 1, C, 0, 1, NP, 0, 92 },
    { 93, "B8G8R8X8_UNORM_SRGB", 4, 1, 1, C, 0, 0, NP, 0, 92 },
    { 94, "BC6H_TYPELESS", 16, 4, 4, B, 0, 1, NP, 0, 94 },
    { 95, "BC6H_UF16", 16, 4, 4, B, 0, 0, NP, 0, 94 },
    { 96, "BC6H_SF16", 16, 4, 4, B, 0, 0, NP, 0, 94 },
    { 97, "BC7_TYPELESS", 16, 4, 4, B, 1, 1, NP, 0, 97 },
    { 98, "BC7_UNORM", 16, 4, 4, B, 1, 0, NP, 0, 97 },
    { 99, "BC7_UNORM_SRGB", 16, 4, 4, B, 1, 0, NP, 0, 97 },
    { 100, "AYUV", 4, 1, 1, C, 1, 0, NP, 0, 100 },         /* YUY2FMT: the packed video formats of DXGI (memory-only, agx_fmt_hw valid 0): AYUV / Y410 / Y416 4:4:4(:4), Y210 / Y216 4:2:2 */
    { 101, "Y410", 4, 1, 1, C, 1, 0, NP, 0, 101 },
    { 102, "Y416", 8, 1, 1, C, 1, 0, NP, 0, 102 },
    { 107, "YUY2", 4, 2, 1, C, 0, 0, NP, 0, 107 },        /* YUY2FMT (VIDEO.md): packed 4:2:2, Y0 U Y1 V per 2 pixels, memory-only (agx_fmt_hw valid 0); returned only with agx_fmt_yuy2_on */
    { 108, "Y210", 8, 2, 1, C, 0, 0, NP, 0, 108 },
    { 109, "Y216", 8, 2, 1, C, 0, 0, NP, 0, 109 },
    { 115, "B4G4R4A4_UNORM", 2, 1, 1, C, 1, 0, NP, 0, 115 },
};
#undef C
#undef D
#undef DS
#undef B
#undef P
#undef NP

int agx_fmt_yuy2_on;                                         /* YUY2FMT (retired: always 1), set by agx_d11_res_create (this file also links without the gg mask) */

const agx_fmt *agx_fmt_get(uint32_t dxgi)
{
    unsigned lo = 0, hi = (unsigned)(sizeof fmts / sizeof fmts[0]);

    while (lo < hi) {                                        /* the table is sorted by dxgi */
        unsigned mid = (lo + hi) / 2;

        if (fmts[mid].dxgi == dxgi)
            return (dxgi >= 100u && dxgi <= 109u && !agx_fmt_yuy2_on) ? NULL : &fmts[mid];
        if (fmts[mid].dxgi < dxgi)
            lo = mid + 1;
        else
            hi = mid;
    }
    return NULL;
}

uint32_t agx_fmt_row_bytes(const agx_fmt *f, uint32_t w)
{
    return f->bw > 1 ? (w + f->bw - 1) / f->bw * f->bytes : w * f->bytes;
}

uint32_t agx_fmt_rows(const agx_fmt *f, uint32_t h)
{
    return f->bh > 1 ? (h + f->bh - 1) / f->bh : h;
}

static uint16_t f32_to_f16(float v)
{
    uint32_t x;
    uint32_t sign, e, m;

    memcpy(&x, &v, 4);
    sign = (x >> 16) & 0x8000u;
    e = (x >> 23) & 0xffu;
    m = x & 0x7fffffu;
    if (e == 0xffu)                                          /* inf / NaN */
        return (uint16_t)(sign | 0x7c00u | (m ? 0x200u : 0));
    {
        int32_t he = (int32_t)e - 127 + 15;

        if (he >= 31)
            return (uint16_t)(sign | 0x7c00u);               /* overflow: inf */
        if (he <= 0) {                                       /* subnormal or zero (round to nearest even) */
            uint32_t full, shift, r;

            if (he < -10)
                return (uint16_t)sign;
            full = m | 0x800000u;
            shift = (uint32_t)(14 - he);
            r = full >> shift;
            if ((full >> (shift - 1)) & 1u && ((full & ((1u << (shift - 1)) - 1u)) || (r & 1u)))
                r++;
            return (uint16_t)(sign | r);
        }
        {
            uint32_t r = ((uint32_t)he << 10) | (m >> 13);

            if ((m & 0x1000u) && ((m & 0xfffu) || (r & 1u)))
                r++;                                         /* carries into the exponent correctly */
            return (uint16_t)(sign | r);
        }
    }
}

static uint32_t clamp_u(float v, uint32_t max)
{
    if (!(v > 0.0f))                                         /* also NaN */
        return 0;
    if (v >= (float)max)
        return max;
    return (uint32_t)v;
}

/* SRGBCLR: srgb8_thr[k] is the linear value whose sRGB encoding is (k + 0.5) / 255, so the number of thresholds <= v is round(255 * encode(v)); no libm in the UMD */
static const float srgb8_thr[255] = {
    0.000151763492f, 0.000455290475f, 0.000758817459f, 0.00106234444f, 0.00136587143f,
    0.00166939841f, 0.00197292539f, 0.00227645238f, 0.00257997936f, 0.00288350634f,
    0.0031883009f, 0.00350925935f, 0.00384831493f, 0.00420574803f, 0.00458183274f,
    0.00497683725f, 0.00539102416f, 0.00582465078f, 0.00627796943f, 0.00675122763f,
    0.00724466842f, 0.0077585305f, 0.00829304845f, 0.00884845295f, 0.00942497089f,
    0.0100228256f, 0.0106422369f, 0.0112834213f, 0.0119465921f, 0.0126319598f,
    0.0133397316f, 0.014070112f, 0.0148233028f, 0.0155995031f, 0.0163989095f,
    0.0172217161f, 0.0180681146f, 0.0189382945f, 0.0198324428f, 0.0207507446f,
    0.0216933829f, 0.0226605384f, 0.0236523902f, 0.024669115f, 0.0257108881f,
    0.0267778826f, 0.0278702702f, 0.0289882206f, 0.0301319019f, 0.0313014806f,
    0.0324971216f, 0.0337189882f, 0.0349672424f, 0.0362420443f, 0.037543553f,
    0.0388719259f, 0.0402273192f, 0.0416098877f, 0.0430197848f, 0.0444571628f,
    0.0459221727f, 0.047414964f, 0.0489356854f, 0.0504844842f, 0.0520615066f,
    0.0536668976f, 0.0553008013f, 0.0569633604f, 0.0586547169f, 0.0603750115f,
    0.0621243839f, 0.0639029729f, 0.0657109163f, 0.0675483509f, 0.0694154125f,
    0.0713122362f, 0.0732389559f, 0.0751957047f, 0.077182615f, 0.0791998181f,
    0.0812474446f, 0.0833256241f, 0.0854344855f, 0.087574157f, 0.0897447658f,
    0.0919464383f, 0.0941793004f, 0.096443477f, 0.0987390924f, 0.10106627f,
    0.103425133f, 0.105815802f, 0.108238401f, 0.110693048f, 0.113179865f,
    0.11569897f, 0.118250482f, 0.12083452f, 0.1234512f, 0.12610064f,
    0.128782955f, 0.131498261f, 0.134246673f, 0.137028306f, 0.139843272f,
    0.142691686f, 0.14557366f, 0.148489305f, 0.151438734f, 0.154422057f,
    0.157439385f, 0.160490827f, 0.163576493f, 0.166696492f, 0.169850932f,
    0.17303992f, 0.176263564f, 0.179521971f, 0.182815248f, 0.186143498f,
    0.189506829f, 0.192905345f, 0.196339151f, 0.19980835f, 0.203313045f,
    0.20685334f, 0.210429338f, 0.21404114f, 0.217688849f, 0.221372565f,
    0.225092389f, 0.228848422f, 0.232640764f, 0.236469515f, 0.240334772f,
    0.244236636f, 0.248175205f, 0.252150577f, 0.256162849f, 0.260212118f,
    0.264298482f, 0.268422037f, 0.272582879f, 0.276781103f, 0.281016805f,
    0.285290081f, 0.289601024f, 0.293949728f, 0.298336289f, 0.302760799f,
    0.307223352f, 0.31172404f, 0.316262956f, 0.320840192f, 0.325455841f,
    0.330109993f, 0.33480274f, 0.339534173f, 0.344304382f, 0.349113458f,
    0.353961491f, 0.35884857f, 0.363774785f, 0.368740224f, 0.373744977f,
    0.378789131f, 0.383872775f, 0.388995998f, 0.394158885f, 0.399361525f,
    0.404604005f, 0.409886411f, 0.41520883f, 0.420571347f, 0.42597405f,
    0.431417022f, 0.43690035f, 0.442424119f, 0.447988412f, 0.453593316f,
    0.459238914f, 0.46492529f, 0.470652528f, 0.476420711f, 0.482229923f,
    0.488080246f, 0.493971763f, 0.499904557f, 0.505878709f, 0.511894303f,
    0.517951419f, 0.524050139f, 0.530190544f, 0.536372716f, 0.542596734f,
    0.54886268f, 0.555170635f, 0.561520677f, 0.567912887f, 0.574347344f,
    0.580824128f, 0.587343319f, 0.593904994f, 0.600509233f, 0.607156115f,
    0.613845717f, 0.620578117f, 0.627353395f, 0.634171626f, 0.641032889f,
    0.647937261f, 0.654884819f, 0.66187564f, 0.668909801f, 0.675987377f,
    0.683108445f, 0.690273081f, 0.697481362f, 0.704733362f, 0.712029156f,
    0.719368822f, 0.726752432f, 0.734180063f, 0.741651788f, 0.749167683f,
    0.756727821f, 0.764332277f, 0.771981125f, 0.779674438f, 0.787412289f,
    0.795194753f, 0.803021903f, 0.810893811f, 0.81881055f, 0.826772194f,
    0.834778813f, 0.842830482f, 0.850927271f, 0.859069253f, 0.867256499f,
    0.875489082f, 0.883767073f, 0.892090542f, 0.900459561f, 0.908874202f,
    0.917334534f, 0.925840628f, 0.934392556f, 0.942990386f, 0.95163419f,
    0.960324036f, 0.969059996f, 0.977842139f, 0.986670534f, 0.99554525f
};

static uint8_t srgb8_encode(float v)
{
    uint32_t lo = 0, hi = 255;

    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;

        if (srgb8_thr[mid] <= v)
            lo = mid + 1;
        else
            hi = mid;
    }
    return (uint8_t)lo;
}

uint32_t agx_fmt_pack_rgba(const agx_fmt *f, const float rgba[4], uint8_t *out)
{
    float c[4];
    uint32_t i;

    if (!f || f->pack == AGX_FMTP_NONE)
        return 0;
    memcpy(c, rgba, sizeof c);
    if (f->bgr) {
        float t = c[0];

        c[0] = c[2];
        c[2] = t;
    }
    memset(out, 0, f->bytes);
    for (i = 0; i < f->nch; i++) {
        switch (f->pack) {
        case AGX_FMTP_UNORM8: {
            float v = !(c[i] > 0.0f) ? 0.0f : (c[i] > 1.0f ? 1.0f : c[i]);   /* NaN -> 0 */

            out[i] = (uint8_t)(v * 255.0f + 0.5f);
            break;
        }
        case AGX_FMTP_SRGB8: {
            float v = !(c[i] > 0.0f) ? 0.0f : (c[i] > 1.0f ? 1.0f : c[i]);   /* NaN -> 0 */

            if (i < 3)                                       /* the pack is applied after the BGR swap: channels 0..2 are the colour channels */
                out[i] = srgb8_encode(v);
            else
                out[i] = (uint8_t)(v * 255.0f + 0.5f);
            break;
        }
        case AGX_FMTP_FLOAT16: {
            uint16_t h = f32_to_f16(c[i]);

            out[i * 2] = (uint8_t)h;
            out[i * 2 + 1] = (uint8_t)(h >> 8);
            break;
        }
        case AGX_FMTP_FLOAT32:
            memcpy(out + i * 4, &c[i], 4);
            break;
        case AGX_FMTP_UINT8:
            out[i] = (uint8_t)clamp_u(c[i], 0xffu);
            break;
        case AGX_FMTP_UINT16: {
            uint32_t u = clamp_u(c[i], 0xffffu);

            out[i * 2] = (uint8_t)u;
            out[i * 2 + 1] = (uint8_t)(u >> 8);
            break;
        }
        case AGX_FMTP_UINT32: {
            uint32_t u = clamp_u(c[i], 0xffffff00u);          /* the largest float below 2^32 */

            memcpy(out + i * 4, &u, 4);
            break;
        }
        default:
            return 0;
        }
    }
    if (f->dxgi == 88u)                                      /* B8G8R8X8: the X byte is written as 0xff (an opaque pixel) */
        out[3] = 0xff;
    return f->bytes;
}
