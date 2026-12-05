// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_msaa.h - GG3SPEC M (GG3M): MSAA 2 / 4 / 8, behind AGX_GG_MSAA.  The pure facts of the hardware-proven MSAA passes (agxgen rules msaa_pass / msaa_surface / msaa_store_only, #1515 / #1309): sample code, stretch
 * of the private multisample surface, the per-sample-count user-block words, the D3D standard sample positions, the target-mask nibble, the quality-level and format-support answers.  Portable: no Windows header. */
#ifndef AGXUMD_MSAA_H
#define AGXUMD_MSAA_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_MSAA_MAX_SAMPLES 8u
#define AGX_MSAA_MAX_BYTES_4X 16u       /* G4A M1 (G4DEC 7, g4_f16x2_ms4_cr): 16 bytes per sample at 4x (2 x rgba16f), several targets */
#define AGX_MSAA_MAX_BYTES   8u        /* the captured envelope: at most 8 bytes of colour per sample (r_ms2 / 4 / 8 are rgba8; GG3SPEC 5.6) */

/* the multisample state of a render target (agx_target / agx_scene_target): samples 0 / 1 = a plain target.  With samples 2 / 4 / 8 the target's allocation (gpu_va, size_bytes) IS the private multisample surface
 * (agx_gen1_ms_size: data + tag plane, rounded to 0x4000; width / height = the logical size) and the pass resolves into `res` when res_on (ResolveSubresource folded into the pass, store-and-resolve) */
typedef struct agx_msaa {
    uint32_t samples;
    uint32_t res_on;
    uint64_t res_va, res_size;
    uint32_t res_pitch, res_id, res_dxgi;
    uint32_t res_nocomp;                /* MSTYPE: the resolve destination is a plain (uncompressed) texture: its write state has no compression marks and no tag */
} agx_msaa;

int agx_msaa_count_ok(uint32_t samples);                                     /* 1 for 2, 4, 8 */
uint32_t agx_msaa_code(uint32_t samples);                                    /* TexState sample_code: 2 -> 0, 4 -> 1, 8 -> 2 (the 1x state keeps 0) */
void agx_msaa_stretch(uint32_t samples, uint32_t *sx, uint32_t *sy);         /* the stored surface is W x sx by H x sy: 2x 1x2, 4x 2x2, 8x 4x2 (formats.MS_FACTOR) */
void agx_msaa_user(uint32_t samples, uint32_t *msaa_mode, uint32_t *tile_w, uint32_t *tile_h);   /* rules.MSAA_USER; 1 sample: 0, 32, 32 */
int agx_msaa_position(uint32_t samples, uint32_t i, uint32_t *x16, uint32_t *y16);               /* rules.SAMPLE_POSITIONS, 1/16 pixel; -1 when i >= samples */
uint32_t agx_msaa_target_mask(uint32_t samples);                              /* D1 target mask word msaa_code field (bits 8..11): 5 * log2 samples (rules.msaa_target_mask >> 4) */

/* the levels of a count above 1 (count 1 stays the old rule of agx_d3d11_msaa_levels): 0 without AGX_GG_MSAA, else 1 level at 2 / 4 / 8 for a colour render-target format whose bytes per sample are within
 * the captured envelope, 0 at 16 / 32 and for every other format.  `bytes` = bytes per sample of the format (0 = unknown) */
uint32_t agx_msaa_levels(uint32_t samples, uint32_t rt_or_depth, uint32_t bytes);
/* D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET | _MULTISAMPLE_LOAD for such a format, 0 without the bit (CheckFormatSupport).  These are the DDI values (d3d10umddi.h), NOT the
 * D3D11 API ones (0x200000 / 0x400000): the DDI has no MULTISAMPLE_RESOLVE bit (the runtime derives it), and the API values are other bits in the DDI (0x20000 = UAV_READS, 0x40000 / 0x400000 undefined),
 * which made the runtime reject the adapter at D3D11CreateDevice (MSFIX.md) */
#define AGX_FSUP_MS_RENDERTARGET 0x00000008u
#define AGX_FSUP_MS_LOAD         0x00000010u
uint32_t agx_msaa_format_bits(uint32_t rt_or_depth, uint32_t bytes);

/* MSFIX2: the cast-set rule d3d11.dll checks at D3D11CreateDevice (CDevice::LLOCompleteLayerConstruction, 10.0.28000 arm64 0x180177a54 .. 0x180177ed4).  For every TYPELESS format it reads the driver's
 * quality levels at counts 2 .. 31, then for every other member of the format's cast set: a member whose FL requirement forbids MSAA must not report MULTISAMPLE_RENDERTARGET; the members it allows must all
 * agree on that bit; a member with the bit must report the typeless format's levels at every count ("MSAA quality for parent != child"), one without it 0.  Any miss fails the device creation.
 * So MSAA is all-or-nothing per family, and the typeless format reports the family's levels.  Returns 1 and the family of `dxgi` (fam[0] = the typeless format, then the members the requirements allow MSAA
 * for, from CD3D11FormatHelper s_FormatDetail / s_D3D11_*_FormatRequirements), 0 for a format outside every family (no runtime check: its own answer stands) */
int agx_msaa_cast_family(uint32_t dxgi, const uint8_t **fam, unsigned *n);

#ifdef __cplusplus
}
#endif
#endif
