// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_props: the pool-request ("UMA") words of the submit user block, computed the way Apple's AGXMetalG17X user-space driver computes them.
 * Source (AGXMetalG17X, macOS 27 M5 dump): RenderPipeline::constructSpillParams, SpillInfoGen4 ctor,
 * checkSpillParamsForFragment, allocateUSCSpillBuffer, RenderContext init (tile-storage terms).
 * Pure functions, no dependencies.  Not wired into the generator.  */
#ifndef AGXUMD_PROPS_H
#define AGXUMD_PROPS_H
#include <stdint.h>

/* The four words of one descriptor (user +0x140.. for the TA, +0x550.. for the 3D unit). */
struct agx_uma_words { uint64_t min_pool, ideal_pool, word2, self_reserve; };

/* Device constants (M5 Pro, 20 cores).  Derived by fit from the corpus and confirmed by exact match of the TA and 3D default classes:
 * ptc_max_count 0x60 (code default), dev+0x1c44 = 2, (dev+0x1c1c*2)/dev+0x1c44 = 8, MaxActiveUSCsInMGPU = dev+0x1c78 = 10, dev+0x1c7c = 20. */
#define AGX_PROPS_PTC 96
#define AGX_PROPS_D1 2
#define AGX_PROPS_USC_MAX 10
#define AGX_PROPS_USC_TA 8        /* min(10, (dev+0x1c1c * 2) / D1) */
#define AGX_PROPS_N2 20
#define AGX_PROPS_N2_TA 16

/* One pipeline stage's spill parameters (constructSpillParams, vertex or fragment side).
 * scratch_units = max(var+0x450 + var+0x42c, var+0x554) (vertex) / (fragment: max(this+0x588 + this+0x564, fv+0x554)), t438 = var+0x570 + var+0x574 * param (vertex this+0x438, fragment this+0x570).
 * All are fields of the compiler reply (FlatBuffer); a shader without scratch and stack has both 0. */
struct agx_stage_spill { uint32_t a, b, iv1, iv2, p0, p4; };
void agx_props_stage(struct agx_stage_spill *o, uint32_t scratch_units, uint32_t t438);

/* TA words of a pass whose vertex stages merge to (scratch_units, t438); capped = the TA descriptor (IOGPUResourceInfo != 0), which limits the USC count to 8. */
struct agx_uma_words agx_props_uma_ta(uint32_t scratch_units, uint32_t t438, int capped);

/* 3D words.  Tile terms from the framebuffer: tile width / height, samples, bytes per pixel (tile_bytes_per_pixel of the user block), a = AttachmentInfo+0x904 (0 for all captured color passes).
 * Fragment stage (scratch_units, t438) as above; frag_1004 = fragment variant +0x1004 (compiler reply field; 0 for the plain shaders, nonzero for the texturing / a2c_1x / sint-output class). */
struct agx_uma_words agx_props_uma_3d(uint32_t tile_w, uint32_t tile_h, uint32_t samples, uint32_t bpp, uint32_t a,
                                      uint32_t scratch_units, uint32_t t438, uint32_t frag_1004);

/* A render pass runs several programs (the user vertex / fragment pipelines and driver helper programs: clear, background / end-of-tile); the pool request
 * is the element-wise maximum over them (SpillInfoGen4::checkSpillParamsForFragment / ...Vertex keep running maxima in the SpillConfig).  One stage of a pass: */
struct agx_stage_in { uint32_t scratch, t438, frag_1004; };
/* A driver helper program of the pass (no user spill, stack field 42 + 38 of its reply: any value 1..128 gives the same words; 16 = two 8-byte levels). */
#define AGX_PROPS_HELPER_T438 16
struct agx_uma_words agx_props_ta_merge(const struct agx_stage_in *st, int n, int capped);
struct agx_uma_words agx_props_3d_merge(uint32_t tile_w, uint32_t tile_h, uint32_t samples, uint32_t bpp, uint32_t a, const struct agx_stage_in *st, int n);

/* The pool request of a pass with one vertex stage `vs`, one fragment stage `fs` and the driver's helper program: the TA words and the 3D words (tile size, samples, bytes per pixel of the pass). */
void agx_props_pass(const struct agx_stage_in *vs, const struct agx_stage_in *fs, uint32_t tile_w, uint32_t tile_h, uint32_t samples, uint32_t bpp, struct agx_uma_words *ta, struct agx_uma_words *d3);

/* Stage inputs from the compiler reply (see PROGRAM-PROPS.md section 4): frame bytes per thread without / with one call level (fields 41 / 14), field 31, stack
 * bytes base / per level (fields 42 / 38), fragment info field 0; depth = maxCallStackDepth of the pipeline descriptor (default 1). */
struct agx_reply_stage { uint32_t f41, f14, f31, f42, f38, frag_f0; };
struct agx_stage_in agx_props_stage_from_reply(const struct agx_reply_stage *r, uint32_t depth);
/* The same from the properties of agx3c's compile result: frame_words (32-bit words of per-thread stack frame, spill + arrays) -> f41 = f14 = 4 * frame_words. */
struct agx_reply_stage agx_props_reply_from_agx3c(uint32_t frame_words, uint32_t stack_base_bytes, uint32_t stack_level_bytes, uint32_t frag_f0);

/* user +0x838: dev sampler-heap counter (device+0x2594) at the first draw of the pass: 0 -> 0, n -> n + 1; 0 for a pass without a draw. */
uint32_t agx_props_f838(int has_draw, uint32_t sampler_heap_count);

/* low dword of +0x370 / +0x6e8 (background program word): fb+0x1324 when the pass loads a background, else 0 (the high dword is not derived here). */
uint32_t agx_props_bg_low(int has_background, uint32_t fb_1324);
#endif
