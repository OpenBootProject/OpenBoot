// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_smpdesc.h - the 64-bit hardware sampler word of the AGX G17X (GG2SPEC C.5).  Portable C, pure.
 * Source: AGX::SamplerStateEncoderGen5<HAL300::TextureFormatTable>::SamplerStateFields::SamplerStateFields(SamplerDescriptor const&) of AGXMetalG17X (analysed in GG2C1,
 * gpudb #1768 gives the bit positions), checked against the sampler records of the capture corpus (the 7 distinct samplers of the r_tex_* / r3_tex_* scenes).
 * Nothing calls this yet: GG2C3 replaces sampler_of / sampler_word of gen1.c behind a support bit. */
#ifndef AGXUMD_SMPDESC_H
#define AGXUMD_SMPDESC_H

#include <stdint.h>

/* hardware address mode (bits 29..37, three bits per axis) */
#define AGX_SMP_CLAMP 0u          /* clamp to edge */
#define AGX_SMP_REPEAT 1u
#define AGX_SMP_MIRROR 2u         /* mirrored repeat */
#define AGX_SMP_BORDER 3u         /* clamp to border colour */
#define AGX_SMP_MIRROR_ONCE 5u    /* Metal mirrorClampToEdge */

#define AGX_SMP_MIP_NONE 0u
#define AGX_SMP_MIP_NEAREST 1u
#define AGX_SMP_MIP_LINEAR 2u

#define AGX_SMP_RED_NONE 0u       /* weighted average */
#define AGX_SMP_RED_MIN 1u
#define AGX_SMP_RED_MAX 2u

/* hardware compare function codes (bits 39..41 with bit 42 set) */
#define AGX_SMP_CMP_LEQUAL 0u
#define AGX_SMP_CMP_GEQUAL 1u
#define AGX_SMP_CMP_LESS 2u
#define AGX_SMP_CMP_GREATER 3u
#define AGX_SMP_CMP_EQUAL 4u
#define AGX_SMP_CMP_NOT_EQUAL 5u
#define AGX_SMP_CMP_ALWAYS 6u
#define AGX_SMP_CMP_NEVER 7u

#define AGX_SMP_BORDER_TRANSPARENT 0u
#define AGX_SMP_BORDER_OPAQUE_BLACK 1u
#define AGX_SMP_BORDER_OPAQUE_WHITE 2u

typedef struct agx_smpdesc_in {
    int min_linear, mag_linear;
    uint32_t mip;             /* AGX_SMP_MIP_* (bit 27 nearest / bit 28 linear; only with normalised coordinates) */
    uint32_t max_aniso;       /* 1..16; log2 (rounded up) goes into bits 20..22 when >= 2, only with normalised coordinates */
    uint32_t addr[3];         /* AGX_SMP_* for U, V, W */
    int pixel_coords;         /* non-normalised coordinates (bit 38): repeat / mirror become clamp, no mip, no anisotropy; D3D11 never sets it */
    uint32_t reduction;       /* AGX_SMP_RED_*: when not NONE the compare field is the reduction (bits 39 / 40) and there is no comparison */
    int compare;              /* 1: a comparison sampler */
    uint32_t cmp_func;        /* AGX_SMP_CMP_* (only with compare) */
    float lod_min, lod_max, lod_bias;
    uint32_t border;          /* AGX_SMP_BORDER_* */
} agx_smpdesc_in;

/* The word.  A sampler with neither comparison nor reduction gets the field Metal's default sampler has in every capture (compare NEVER with bit 42): the shader's texture instruction decides
 * whether the compare is used. */
uint64_t agx_smpdesc_encode(const agx_smpdesc_in *in);

/* D3D11 translation.  filter = D3D11_FILTER (bit 0 mip linear, bit 2 mag linear, bit 4 min linear, bit 6 anisotropic, bits 7..8: 0 standard, 1 comparison, 2 minimum, 3 maximum),
 * addr = D3D11_TEXTURE_ADDRESS_MODE (1 wrap, 2 mirror, 3 clamp, 4 border, 5 mirror once), cmp = D3D11_COMPARISON_FUNC (1 never .. 8 always), border = the four border floats.
 * Returns 0 when everything was exact, 1 when the border colour had to be rounded to one of the three the hardware has (nearest in max-channel distance; Metal has no custom border),
 * -1 for an unknown address mode / comparison / filter value (out is then a default sampler).  Anisotropic filters take linear min / mag / mip. */
int agx_smpdesc_from_d3d11(uint32_t filter, const uint32_t addr[3], float lod_bias, uint32_t max_aniso, uint32_t cmp, const float border[4], float lod_min, float lod_max, agx_smpdesc_in *out);

#endif /* AGXUMD_SMPDESC_H */
