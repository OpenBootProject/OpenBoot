// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_gen1.h - pass generator v1 of the D3D12 user-mode driver: the PORT of agxgen's builder (tools/agxgen build.py / rules.py / layout.py / texstate.py) for the scene class the
 * front layer captures.  Portable C (libc + the core's pure replay code + the generated pack headers), no Windows headers.
 *
 * Where v0 (agxumd_gen.h) instantiates one captured template, v1 BUILDS the pass:
 *   - generated through the genpack headers (win/gpu/agxumd/gen, derived from the same XML as the Python codec): the VDM stream and its PPP records, the attachment / store sets, D0, the
 *     default sampler, the scissor / depth-bias entries, the 0x9d0-byte user block, the vertex / index data placement, the clear colours, the viewport and cull / fragment-control
 *     records, the sampled-texture state and memory;
 *   - hand-ported rule functions, each with the Python function and line it follows and its status (P proven / H inference) in a comment;
 *   - PLACED from the program pack (agxumd_progpack.h, one pack per shader pair and pass class): the opaque items (VA 0 table template, program heap, USC prefix and code records,
 *     ETAB records, driver constant tables, scene block, vertex / fragment ESL blocks, background / end-of-tile programs), their relocation sites re-encoded for the layout,
 *     the pipeline's launch words and the program-property words.
 * The generator never selects a donor: the pack of a shader pair is registered with it (agx_gen1_add_pack) by the keys of the two shaders (the FNV-1a of the bytes the runtime
 * handed over), exactly as the shader cache of v0 is keyed.  A pass whose pipeline has no pack is REFUSED with a reason, never approximated.
 *
 * The scene class (everything else is refused with the reason of the first feature outside): one compressed colour target of any size 1..16384 in one of the six 8-bit formats (rgba8, bgra8,
 * rgba8 sRGB, rgba8 snorm, r8, rg8; agx_gen1_rt_size) cleared and stored (CAPTURE-G-GEN 10: or 2..4 compressed targets of one 4-byte four-component format, each cleared and stored, target k
 * >= 1 at the application's VA), optionally one depth target of the same size (depth32_float, depth32_float + stencil8, depth16_unorm; the depth cleared, the stencil cleared or loaded) and stored, one pipeline launch of triangle lists (several pipeline objects of equal shaders and raster state are allowed: a change of depth-stencil
 * state between draws re-emits the fragment-control records), direct and indexed (u16 / u32) draws, a viewport and an optional scissor, optionally one sampled texture + sampler.
 * AGX UNRESOLVED(shader-flags): the rules that read the Metal / HLSL source text in Python (interpolation, depth output, barycentric, discard, framebuffer fetch) are fixed to
 * "smooth, none of the others" here: the pack's pipeline record words are those of programs without them; a pipeline whose shader info says otherwise is not in any pack.
 * AGX UNRESOLVED(attach-tail): the four constant blocks of the attachment pool (rules.attach_tail, status H "copied template", Q9) are in no program pack (BLOBPACK.md lists none, the
 * generated rules header withholds them): they are ported from rules.py as the literal bytes it holds.
 *
 * Memory: every pool of the layout is one kmt allocation at the VA of agxgen's layout.py (VA 0 table at 0, USC heap at 2^40, ...: the only layout proven on hardware); the render
 * target(s) are the application's allocations and must lie at the VAs the layout gives them (agx_gen1_target_va).  The container the bridge writes is the same set of segments.
 */
#ifndef AGXUMD_GEN1_H
#define AGXUMD_GEN1_H

#include <stddef.h>
#include <stdint.h>
#include "agx3_binding.h"        /* AGX3_PSF_* (G7IMPLB2) */
#include "agxumd_cmd.h"
#include "agxumd_gen.h"
#include "agxumd_kmt.h"
#include "agxumd_pipe.h"
#include "agxumd_progpack.h"

#ifdef __cplusplus
extern "C" {
#endif

/* result codes: AGX_GEN_OK (0), AGX_GEN_E_* of agxumd_gen.h (ARG, UNSUPPORTED, PSO (no pack), BUFFER, KMT, BUSY, NOMEM) */
#define AGX_GEN1_MAX_PIPE_PACKS 128u  /* shader pairs of one pass (D.24: was 4; = AGX_SCENE_MAX_PIPES) */
#define AGX_GEN1_MAX_PACKS 64u        /* template pack images a front loads from files (agxumd_front.c f->packs); NOT the registry size */
/* D.17: the registry of registered packs (one per compiled (shader pair, key) and class) grows on demand up to this many entries per device; at the limit the least recently used entry is
 * evicted instead of refusing the registration (098: DWM's working set did not fit the old fixed 64 = about 12 pipelines x 5 classes) */
#define AGX_GEN1_PACK_LIMIT 4096u

typedef struct agx_gen1_config {
    uint32_t pass_id;                 /* user word +0x810; 0 = the first captured triangle's value (build.py DEFAULT_CTX) */
    uint32_t slot_id;                 /* resource slot id base (trailer entries; the container does not carry them); 0 = 0x14 */
    uint64_t spare_va;                /* MSLOOP4B (MS4SPARE): non-zero = the generator's own spare 1x allocation of a store-only MSAA pass (R_RT0) sits here instead of the layout VA */
    uint64_t high_base;               /* TLB.md discriminator (a): non-zero = the pools behind the render targets (PIPE_HEAP .. DEPTHBIAS) start here instead of right after RT_DEPTH / RT_COLOR0;
                                       * 0 = the proven layout.  Set by the generator itself under AGXUMD_CODEVA_ROTATE (agx_gen1_set_va_rotate), never by the front */
    uint32_t set_load;                /* DWMCHAIN (UMD knob ChainLoad, default 0 = the refusal of stage 2): 1 = a Load / region-regime pass (dwm's) may take a pool set; set by the generator itself (agx_gen1_set_load_sets), never by the front's config */
    uint32_t set;                     /* CHAINBLOB (RE-ANSWER-PERFPIPE stage 2): 0 = the proven layout; 1 .. AGX_GEN1_NSETS - 1 = a rotating pool set (STREAM .. CTXSW from AGX_GEN1_SET_LOW(set), PIPE_HEAP ..
                                       * DEPTHBIAS from AGX_GEN1_SET_HIGH(set), CONST_TABLE / ETAB / USC_HEAP behind them: the targets keep their VAs, the gaps of the base sizes stay).  VA0 is shared by every set.
                                       * Set by the generator itself (agx_gen1_use_set), never by the front's config */
} agx_gen1_config;

/* CHAINBLOB: the pool sets.  A multi-pass blob of the chain path puts pass j into a set of its own, so the passes of one blob and the blob built behind it never share a pool VA (the GPU may still read
 * pass j while pass j + 1 is placed).  Low pools inside the 32 MiB alias window, high pools in 4 MiB windows below the swapchain window, under the one POOLFIX moves the pools of set 0 to (dwm: its VidMm-placed targets sit at
 * 0x10009000000 and above, the layout targets of a 4K colour + depth pair end below 0x10004800000, set 16 starts at 0x10004c00000); a pass whose layout does not fit is refused with AGX_GEN_E_NOSET (the front then runs it alone in set 0). */
#define AGX_GEN1_NSETS            17u                      /* set 0 = the proven layout, 1 .. 16 = the rotating sets */
#define AGX_GEN1_SET_LOW_STRIDE   0x100000ull
#define AGX_GEN1_SET_HIGH_STRIDE  0x400000ull
#define AGX_GEN1_SET_LOW(s)       (0x1000000ull + ((uint64_t)(s) - 1u) * AGX_GEN1_SET_LOW_STRIDE)
#define AGX_GEN1_SET_HIGH(s)      (0x10009000000ull - ((uint64_t)(s) + 1u) * AGX_GEN1_SET_HIGH_STRIDE)   /* below the swapchain window (AGX_GEN1_SWAP_VA_BASE), set 1 one 4 MiB window under the one POOLFIX takes for set 0, then downwards */
#define AGX_GEN_E_NOSET           26   /* CHAINBLOB: the pass cannot take the pool set asked for (layout past the set window, Load / region pack, CodeVaRotate): run it alone in set 0 */
#define AGX_GEN_E_BREAK           27   /* CHAINBLOB: the pass needs the shared VA0 table rewritten while earlier passes of the unsubmitted blob read it: close the blob before this pass */

/* TLB.md discriminator (a): the region the rotated pools take, AGX_GEN1_ROT_SLOTS slots of AGX_GEN1_ROT_STRIDE in the top quarter of the 256 MiB 2^40 window (agx_m2.h AGX_M2_USC_WINDOW) */
#define AGX_GEN1_ROT_BASE   0x1000c000000ull
#define AGX_GEN1_ROT_STRIDE 0x800000ull
#define AGX_GEN1_ROT_SLOTS  8u

typedef struct agx_gen1 agx_gen1;

agx_gen1 *agx_gen1_create(agx_kmt *kmt, const agx_gen1_config *cfg, int *err);
void agx_gen1_destroy(agx_gen1 *g);                   /* also releases a placed pass */
/* TLB.md discriminator (a), AGXUMD_CODEVA_ROTATE (environment, or HKLM\SOFTWARE\AgxUmd\CodeVaRotate; read at create): on = the pools behind the render targets never take a VA that an earlier pass of
 * this process used with another layout: every distinct layout of them (sizes and offsets) gets a slot of its own in the rotation region, the same layout keeps its slot (its parked allocations, the
 * same pages), so a VA is never mapped to new pages inside the process while fewer than AGX_GEN1_ROT_SLOTS layouts have been seen.  Off (default) = the proven layout. */
/* PERF.md section 8: GenArena (the per-pass buffers kept in the generator) and CodeSame (unchanged program pools are not rewritten and the blob says AGX_SUBMIT_FLAGS_CODE_SAME) for this generator;
 * the defaults come from AGXUMD_GENARENA / AGXUMD_CODESAME (HKLM\SOFTWARE\AgxUmd\GenArena / CodeSame), read at agx_gen1_create */
void agx_gen1_set_arena(agx_gen1 *g, int on);
void agx_gen1_set_code_same(agx_gen1 *g, int on);
/* PERF.md section 13 (UMD switch Busy bit 1, AsyncDeep): fn runs once per pass between the build (scene + image, CPU only) and the placement into the pool memory; it waits for the submission in
 * flight and releases its pass (agx_gen1_release), so a pass is built while the previous one runs on the GPU. NULL (default) = the old rule: a placed generator refuses a new pass (AGX_GEN_E_BUSY). */
void agx_gen1_set_pre_place(agx_gen1 *g, void (*fn)(void *user), void *user);
/* PERF.md section 8, tests: the GenFast bits (0 put() fast check, 1 launch-group template, 2 launch placement memo) for the process, instead of AGXUMD_GENFAST */
void agx_gen1_force_genfast(int bits);
/* PERF.md section 8, tests: PoolMap for the process, instead of AGXUMD_POOLMAP */
void agx_gen1_force_poolmap(int v);
/* PERF.md 11.7: the ClearHist bits (1 proven formats, 2 + derived formats, 4 + textured / indexed class) for the process, instead of AGXUMD_CLEARHIST; agx_gen1_clearhist_bits = the value in use.
 * agx_gen1_hist_bg_variant: the colour-pack bytes (40) of a format's background (load = 0) / load program (load = 1) at *at of the code record, NULL = the record's own (rgba8) bytes */
void agx_gen1_force_clearhist(int bits);
void agx_gen1_test_usc_pad(uint32_t bytes);                            /* SHDRGUARD test switch: move the USC records from canonical offset 0x2000 up by this many bytes (0 = off) */
void agx_gen1_test_corrupt_shdr(uint32_t site_offset);                 /* SHDRGUARD test switch: flip a bit of the ldshdr at this item offset before the guard (0 = off) */
void agx_gen1_force_p9tile(int stage, int tpr, int bg40);     /* P9HANG.md round 8: ClearHistStage / TileTpr / HistBg40 for the process, instead of their knobs (-1 = read the knob) */
/* SECS6: the parse of AGXUMD_SECPROBE_VB0 (hex, optional 0x, 1..16 digits): 1 and *va, else 0 */
int agx_gen1_secprobe_vb0_parse(const char *text, uint64_t *va);
void agx_gen1_force_ldpar(int cls, int apple);                 /* P9HANG.md round 9: LoadCls / LoadApple for the process, instead of their knobs (-1 = read the knob) */
void agx_gen1_force_uma_apple(int v);                         /* P9HANG.md round 10: UmaApple for the process, instead of its knob (-1 = read the knob) */
void agx_gen1_force_d0c8(int on);                                 /* P9HANG.md round 8 D0C8 for the process, instead of its knob (-1 = read the knob) */
int agx_gen1_clearhist_bits(void);
const uint8_t *agx_gen1_hist_bg_variant(uint32_t abi, int load, uint32_t *at);
void agx_gen1_set_va_rotate(agx_gen1 *g, int on);
/* INTEGRATION.md 028, many_draws_10k bisection: AGXUMD_DRAW_FIRST / AGXUMD_DRAW_COUNT (environment or HKLM\\SOFTWARE\\AgxUmd\\DrawFirst / DrawCount, read at create): a pass generates only the draws [first, first + count)
 * of its command list (count 0 = up to the last), the rest is not drawn.  Binary search on hardware: halve the window until the first draw whose picture is wrong; 0 / 0 = every draw. */
void agx_gen1_set_draw_window(agx_gen1 *g, uint32_t first, uint32_t count);
/* where the generator's own lines go (the front's log; NULL = nowhere) */
void agx_gen1_set_log(agx_gen1 *g, void (*fn)(void *user, const char *line), void *user);

/* Registers a program pack for the pair of shaders with these keys.  The pack image must stay valid (and unchanged) for the life of the generator; it is validated here
 * (agx_pp_open: untrusted input).  0, or an AGX_GEN_E_* with the reason in agx_gen1_reason(). */
int agx_gen1_add_pack(agx_gen1 *g, uint64_t vs_key, uint64_t ps_key, const void *pack, size_t len);
/* GENGAP: the pack (a Load template, class 8) registered under class cls: 9, or with AGX_GG_GENGAP 10 / 11 (depth + Load); AGX_GEN_E_ARG for any other class */
int agx_gen1_add_pack_cls(agx_gen1 *g, uint64_t vs_key, uint64_t ps_key, const void *pack, size_t len, int cls);
/* GENGAP item 3 (agx_gen1_pass calls it with AGX_GG_GENGAP): every vertex slot a draw's pipeline reads with no buffer bound (a zero slot pointer of a table-mode pipeline, slot 1 of a vs_stride1 program)
 * gets the VA of the generator's zero buffer (one per device, CPU-visible, zero-filled, (vertices or instances + 1) x stride bytes; the indices of an indexed draw bound it) and the compiled stride.
 * 0, or -1 with the reason in why and the draw in *bad */
int agx_gen1_zero_unbound(agx_gen1 *g, agx_scene *sc, char *why, size_t wl, uint32_t *bad);
/* The same, with the program records of the pack's pipeline REPLACED by compiled ones (runtime compile, agxumd_rtc.h): the pack is the template of its scene class, the vertex / fragment code
 * record items (the pipeline table's vs_code / fs_code) take the given bytes in place of the donor's.  The records must outlive the generator; a record longer than the donor's is accepted
 * here and refused at placement when it overlaps another item of the pool (the layout check of the build).  NULL / 0 = keep the pack's own record. */
int agx_gen1_add_pack_ex(agx_gen1 *g, uint64_t vs_key, uint64_t ps_key, const void *pack, size_t len, const void *vs_record, size_t vs_len, const void *fs_record, size_t fs_len);
/* Generator v2: the same, and the pipeline-side words of the pack are DERIVED from `in` (agxumd_pipe.h) instead of kept: vertex launch words, fragment record words, the CF table, both ldshdr
 * class bytes, the vertex ESL block with its uniform window.  The pack stays the template of its scene class (plain, or textured: a pair may be registered once per class; the pass picks the
 * one of its class).  *out gets what was derived (also the unproven flags).  0, or an AGX_GEN_E_* with the reason in agx_gen1_reason() (nothing registered). */
int agx_gen1_add_pack_derived(agx_gen1 *g, uint64_t vs_key, uint64_t ps_key, const void *pack, size_t len, const void *vs_record, size_t vs_len, const void *fs_record, size_t fs_len,
                              const agx_pipe_in *in, agx_pipe_out *out);
/* D.24: the same, registered under the class `cls` (bit 0 textured, 1 depth, 2 indexed, 3 load) instead of the class the template's key text names; only the textured Load class (9) of the Load
 * template is accepted (the pack is marked tex_load: the pass builds it as a textured Load pass) */
int agx_gen1_add_pack_derived_cls(agx_gen1 *g, uint64_t vs_key, uint64_t ps_key, const void *pack, size_t len, const void *vs_record, size_t vs_len, const void *fs_record, size_t fs_len,
                                  const agx_pipe_in *in, agx_pipe_out *out, int cls);
/* D.24: the classes a pair is registered under, as a bit mask over the class values 0..15 (bit c = class c); for the refusal text */
int agx_gen1_hud_depth_off(const agx_scene_pipeline *pi, int cls);   /* CSM11 (AGX_GG_HUDDEPTH): 1 = the pipeline's depth / stencil are off and the depth-class pack lookup may fall back to class & ~2 */
int agx_gen1_x3st_scene(const agx_scene *sc);   /* MSAA6 B1 (MSSTORE2): the 4x 3-target (1 resolve + 2 store-only) pass that runs the x3st pack (class bit 16384) */
uint32_t agx_gen1_view_class(const agx_scene *sc);                                                   /* PACKS: 512 / 1024 / 2048 = the pass shape's Load pack class bit, 0 = plain */
uint32_t agx_gen1_pack_view_classes(const agx_gen1 *g, uint64_t vs_key, uint64_t ps_key);   /* PACKS: the class bits of the capture-derived packs of a pair */
uint32_t agx_gen1_pack_classes(const agx_gen1 *g, uint64_t vs_key, uint64_t ps_key);
/* the pack of a pair is known (CreatePipelineState asks) */
int agx_gen1_has_pack(const agx_gen1 *g, uint64_t vs_key, uint64_t ps_key);
/* D.17: drop every pack (all classes) of a pair, when the last pipeline that uses it is destroyed; returns the number of entries dropped */
uint32_t agx_gen1_drop_packs(agx_gen1 *g, uint64_t vs_key, uint64_t ps_key);
/* registered packs now, and evictions so far (tests, logs) */
uint32_t agx_gen1_pack_count(const agx_gen1 *g);
uint32_t agx_gen1_pack_evictions(const agx_gen1 *g);

/* CAPIMPL4 P3 (AGX_GG_PSUAV, g4_psuav_tex C, gpudb #2462): the D5 block of a pass whose pixel program reads / writes RW textures, Apple's late-frame layout: at +0xb80 a table of four pointers
 * {d1_entry_va (U0/8), the read states (U2/8), the write states (U4/8), the samplers (U6/8)}, the n read states at +0xba0, the n write states behind them, then the three samplers of the capture
 * (0x0000075b60000000, the Load sampler 0x0000071b680f0000, 0x00000700080f0000).  One 2-D, one-level texture per entry (a GPU-tiled resource; tag_va 0 = uncompressed).  d5 / d5_va = the pool's bytes
 * and VA, d5_len its size.  0, or -1 with the reason (n 0 or above AGX_GEN1_PSUAV_TEX_MAX, the block past d5_len, a state the descriptor code refuses). */
#define AGX_GEN1_PSUAV_TEX_MAX 8u
#define AGX_GEN1_PSUAV_TEX_D5 0xb80u
typedef struct agx_gen1_psuav_tex { uint32_t dxgi, width, height; uint64_t base_va, tag_va; } agx_gen1_psuav_tex;
/* G7IMPLB2 (AGX_GG_PSUAVF, G7DECB section 2a; g7_psuav_r32s_early / _uavonly / _cmpx C): the same block in the other window forms.  form = AGX3_PSF_* (agx3_binding.h; 0 = the call above).  The table at +0xb80
 * holds {d1_entry (not with EARLY), read states (not with WONLY / ATOMIC), write states, samplers}; ATOMIC: {d1_entry (not with EARLY), the state table, samplers}: the states of texture index i sit at
 * table + 0x20 (i + 1) (read) and table + 0x200 + 0x20 (i + 1) (write; C for i = 1 at +0x40 / +0x240; the + 1 is I), uncompressed (tag_va 0), the table inside this block behind the samplers (Apple's is the
 * encoder-wide one at 0x18000).  psimg_end = the block's end offset for n textures; psimg_tab = the table's qwords (the pixel window U0.. words), the number of entries returned. */
uint32_t agx_gen1_psimg_end(uint32_t n, uint32_t form);
uint32_t agx_gen1_psimg_tab(uint64_t tab[4], uint64_t d5_va, uint64_t d1_entry_va, uint32_t n, uint32_t form);
int agx_gen1_psuav_tex_d5_f(uint8_t *d5, uint32_t d5_len, uint64_t d5_va, uint64_t d1_entry_va, const agx_gen1_psuav_tex *t, uint32_t n, uint32_t form, char *why, size_t wl);
/* G7IMPLB2 T1 (g7_frag_texbuf C): the D5 block of a pixel program with typed-buffer SRVs: the window {U0 the states (0x20 each, agx_texdesc_buffer_read), U2 the length table, U4 the samplers (the default
 * and the Load sampler of the capture, 0x75b / 0x71b)}.  The length table = qwords {entry 0, texels of buffer 0, buffer 1, ...}: Apple's lives in the encoder-wide block (0x18400); ours is in this block behind
 * the samplers.  Entry 0 is UNKNOWN (U: the capture shows the texel counts at +8 / +0x10 only): written as 0.  The states are indexed by the buffer's t register order (element k).  0 / -1 + reason. */
typedef struct agx_gen1_psbuf { uint32_t dxgi, texels; uint64_t base_va; } agx_gen1_psbuf;
#define AGX_GEN1_PSBUF_MAX 8u
uint32_t agx_gen1_psbuf_end(uint32_t n);
int agx_gen1_psbuf_d5(uint8_t *d5, uint32_t d5_len, uint64_t d5_va, const agx_gen1_psbuf *b, uint32_t n, char *why, size_t wl);
int agx_gen1_tiled2d_states(uint32_t dxgi, uint32_t w, uint32_t h, uint64_t base_va, uint8_t rd[32], uint8_t wr[32]);   /* UAV2: read / write states of a GPU-tiled uncompressed 2-D texture (compute RW in place) */
int agx_gen1_psuav_tex_d5(uint8_t *d5, uint32_t d5_len, uint64_t d5_va, uint64_t d1_entry_va, const agx_gen1_psuav_tex *t, uint32_t n, char *why, size_t wl);
int agx_gen1_register_buffer(agx_gen1 *g, const agx_kmt_alloc *a);     /* CPU visible allocations the generator reads vertex / index / texture bytes from */
void agx_gen1_unregister_buffer(agx_gen1 *g, uint64_t handle);
int agx_gen1_placed(const agx_gen1 *g);

/* How the generator resolves the pipeline ids of the IR to the pipelines the front registered (agx_scene_build); the front sets it once. */
void agx_gen1_set_pso_lookup(agx_gen1 *g, agx_pipe_lookup_fn fn, void *user);
/* agx_pass_gen_fn (agxumd_cmd.h): user = the agx_gen1.  Needs p->cl (set by agx_cl_get_pass) and the pipeline lookup. */
int agx_gen1_pass(void *g, const agx_ir_pass *p, agx_pass_gpu *out);
const char *agx_gen1_reason(const agx_gen1 *g);       /* text of the last refusal, "" after a success */
/* GG3L (spec L.1): what the last refusal names: the draw index in the pass and *kind = AGX_G1F_DRAW (that draw is the cause), AGX_G1F_SPLIT (the first draw over a count limit: the pass splits there) or
 * AGX_G1F_PASS (the pass as a whole; the return is -1).  After a success or a refusal that has not been set: -1 / AGX_G1F_PASS.  kind may be NULL. */
int agx_gen1_fail_draw(const agx_gen1 *g, int *kind);
const agx_gen_result *agx_gen1_last(const agx_gen1 *g);
const agx_scene *agx_gen1_last_scene(const agx_gen1 *g);   /* the scene of the last pass built (NULL before the first): DWMHANG.md Q4 log record */
void agx_gen1_release(agx_gen1 *g);                   /* frees the memory of the placed pass (not the application's targets); with the pool sets on: of every placed set */

/* CHAINBLOB (UMD bit CHAINBLOB): rotating pool sets.  on = 1: every pass is placed into the set agx_gen1_use_set named (0 = the proven layout, the default), VA0 is a generator-owned shared allocation
 * (one allocation at VA 0 kept between passes, rewritten only when the pass's bytes differ).  Hooks (user = the front):
 *   pre_place_set(user, s): before set s is placed: whatever submission used it is complete and set s is released (agx_gen1_release_set);
 *   shared_rewrite(user): the shared VA0 table must be rewritten: returns 0 after every submission that may read it is complete, -1 when a pass of the unsubmitted blob reads it (the pass is then
 *   refused with AGX_GEN_E_BREAK before anything of it is placed).
 * agx_gen1_last / agx_gen1_placed name the set of the last pass. */
typedef struct agx_gen1_set_hooks {
    void (*pre_place_set)(void *user, int set);
    int (*shared_rewrite)(void *user);
    void *user;
} agx_gen1_set_hooks;
void agx_gen1_set_sets(agx_gen1 *g, int on, const agx_gen1_set_hooks *h);
void agx_gen1_use_set(agx_gen1 *g, uint32_t set);
int agx_gen1_sets_on(const agx_gen1 *g);              /* 1 when the sets are in use (not with CodeVaRotate) */
int agx_gen1_set_is_placed(const agx_gen1 *g, uint32_t set);
void agx_gen1_release_set(agx_gen1 *g, uint32_t set);
typedef struct agx_gen1_set_stats { uint32_t set_passes[AGX_GEN1_NSETS], nosets, breaks, shared_same, shared_written, shared_waits, nosets_load, nosets_region, nosets_hibase, nosets_range, nosets_usc, nosets_live; } agx_gen1_set_stats;   /* nosets_*: DWMCHAIN, why the passes that took AGX_GEN_E_NOSET did (a pass counts once, under the first reason): Load pack, region-regime pack, CodeVaRotate high base, a set number / window / pool range that does not fit, a grown code pool, a pool on a live resource */
#define AGX_G1_NOSET_OTHER  0u
#define AGX_G1_NOSET_LOAD   1u
#define AGX_G1_NOSET_REGION 2u
#define AGX_G1_NOSET_HIBASE 3u
#define AGX_G1_NOSET_RANGE  4u
#define AGX_G1_NOSET_USC    5u
/* DWMCHAIN: 1 = a Load / region-regime pass may take a pool set (the front reads the UMD knob ChainLoad); 0 (default) = AGX_GEN_E_NOSET for it, as stage 2 shipped */
void agx_gen1_set_load_sets(agx_gen1 *g, int on);
void agx_gen1_set_stats_get(const agx_gen1 *g, agx_gen1_set_stats *out);

/* Where the layout puts the render targets of a pass class: colour at AGX_GEN1_RT_VA; with a depth target the depth plane follows (agx_gen1_depth_va).  The application allocates its
 * targets there (the committed-resource code of the DDI takes the same constants). */
#define AGX_GEN1_RT_VA      0x10000080000ull
#define AGX_GEN1_DEPTH_VA   0x10000090000ull
/* agx-p1 (PRESENT-PATH P1): the swapchain window. A flip-model swapchain has 2+ back buffers and only one can sit at AGX_GEN1_RT_VA; a GPU-only (shared) target the DDI makes goes here instead, each
 * at its own 64 KB-aligned VA, and the generator places the colour target of a pass at that VA (every other pool keeps its proven VA). Inside the 2^40 user window the KMD reserves, below the
 * completion word (AGX_COMPL_VA). A pass with a depth target keeps the old rule (the depth plane follows the target in the layout). F6FIX.md Q2: a colour target at any other 64 KB-aligned VA is placed where it is too (agx_gen1_rt_at_own_va); with a depth target only the layout VA (AGX UNRESOLVED(rt-placement)). */
/* D3D11-PATH D.27: a vertex or index buffer of this many bytes or more is bound IN PLACE: D0 +0xa0 / the later launch's cell / the index-list address is the buffer's own GPU VA (+ offset), the
 * way Metal binds a buffer argument (render-state report: "D0+0xa0 = q vertex buffer + offset"; the captured vertex buffers sat in their own allocation, page 0x100_00018000), and nothing is copied
 * into the constants pool (104: DWM's 0x27100-byte vertex buffer left the 0x20000-byte pool).  Smaller buffers keep the proven copy (py build.py:_inline_bytes, the parity tests).  No upper size cap. */
#define AGX_GEN1_BUFFER_INPLACE_MIN 0x10000u
/* P9HANG round 20: the colour mask word of PppFr2 in Metal's channel order (r 8, g 4, b 2, a 1) from a D3D RenderTargetWriteMask (r 1, g 2, b 4, a 8) */
uint32_t agx_gen1_hw_colour_mask(uint32_t d3d_mask);
int agx_gen1_buffer_inplace(uint64_t size);
#define AGX_GEN1_SWAP_VA_BASE 0x10009000000ull
#define AGX_GEN1_SWAP_VA_END  0x1000fff0000ull
int agx_gen1_rt_in_swap_window(uint64_t va, uint64_t bytes);
int agx_gen1_rtview_states(uint32_t dxgi, const agx_rtview *v, uint64_t alloc_va, uint32_t write[8], uint32_t read[8]);   /* GG3V: target 0's write / read state words as a view of v (host tests) */
/* G4B R3 / R4 (AGX_GG_RTVIEW): the read state of the WHOLE allocation of `v` (any view of it): Tex2D / Tex2DArray / Tex3D at the allocation base, the tag plane at data_total, multi_level for a chain,
 * levels first..last (word 5 bits 172..175 / 176..183), layers - 1 in depth_m1, w3 bit 30 for page-rounded layers.  The captured forms: g5_rtv_chain_srv (a sampled 6-level chain), the attach / Load read
 * states of g5_rtv_slice_load / _3d_load / _arrmip / _f16_slice / _f32_slice / _r8_slice.  In agxumd_gen1.c (the format rows); a cube is the caller's refusal (no captured cube read state).  0, or -1 for a format without a render-target row or a level outside the chain */
int agx_gen1_rtview_whole_read(uint32_t dxgi, const agx_rtview *v, uint32_t first, uint32_t last, uint64_t alloc_va, uint32_t read[8]);
int agx_gen1_rt_at_own_va(uint64_t va, uint64_t bytes);   /* F6FIX.md Q2: a colour target outside the layout VA and the window, placed where it is (no depth target) */
#define AGX_GEN1_RT_BYTES   0x8000u         /* the 64x64 rgba8 allocation (kept for the proven class); other sizes: agx_gen1_rt_size().alloc */
#define AGX_GEN1_DEPTH_BYTES 0x8000u
#define AGX_GEN1_MAX_DIM    16384u          /* AGX_SUBMIT_MAX_DIM */
#define AGX_GEN1_NRTFMT     15u            /* the six 8-bit formats + rgba16f, rg16f, r16f, r32f, rgba32f, rgb10a2, bgra8 sRGB, bgrx8, a8 (r8 storage) (docs: FORMATS.md) */

/* Render-target size rules (task agx-rtsize; py formats.rt_layout / zls_layout, fbc.Layout).  The six 8-bit colour formats; data plane, tag plane and the allocation (data + tag rounded up to
 * 0x4000) of a compressed target of any size 1..AGX_GEN1_MAX_DIM, one level, one layer, one sample.  The VAs of every pool behind the colour target follow the target's allocation (layout
 * next_va), the depth plane sits at agx_gen1_depth_va(colour allocation).  `subrange` = data + tag < 0x4000: macOS allocates such a target inside the constants pool; generator v1 builds it
 * as an allocation of its own (the only deviation from the Python layout; address words differ, hardware status unknown). */
typedef struct agx_gen1_rtfmt {
    uint32_t dxgi, abi;               /* DXGI_FORMAT_* and AGX_FMT_* */
    const char *name;                 /* the agxgen format name */
    uint32_t bpp;
    uint32_t tag_fill;                /* raw tag the driver pre-fills a compressed target with (py formats.py tag_fill) */
} agx_gen1_rtfmt;
typedef struct agx_gen1_rtsize { uint32_t data, tag, alloc; int subrange; } agx_gen1_rtsize;
/* the sampled texture formats of the generator (py texstate.SAMPLED_FORMATS, the 8-bit colour rows) and the largest side (the texture memory lives in the 0x20000-byte constants pool of the pass) */
#define AGX_GEN1_MAX_TEX 128u
#define AGX_MAX_ARRAY_SLICES 2048u       /* section 16: slices of a 2-D array texture (D3D12's limit; the generator refuses an array whose memory does not fit its pool / shadow) */
typedef struct agx_gen1_texfmt {
    uint32_t dxgi;
    const char *name;                 /* the agxgen format name */
    uint32_t hi, lo;                  /* texture state format code (words 0: bits 6..7 / 8..15) */
    uint8_t swz[4];                   /* read swizzle: enum agx3_swizzle3 per channel */
    uint32_t bpp;
    int srgb;                         /* word 3 bit 12 */
    uint8_t raw_tag;                  /* the tag plane's fill: 0x1f / 0x3f / 0x7f for 1 / 2 / 4 bytes per texel (0xff for 8 / 16) */
    uint8_t bw, bh;                   /* block formats (BC): block size in texels, bpp = bytes per BLOCK, no tag plane, plain (not compressed) memory; 0 = a colour format (1 x 1) */
} agx_gen1_texfmt;
/* bytes of one row of `w` texels / rows of `h` texels of a linear upload of the format (a block row for the block formats) */
uint32_t agx_gen1_tex_row_bytes(const agx_gen1_texfmt *f, uint32_t w);
uint32_t agx_gen1_tex_rows(const agx_gen1_texfmt *f, uint32_t h);
/* the linear mip chain of a sampled texture's own allocation (what the CPU upload of every subresource writes and the generator reads when no CopyTextureRegion of the list carried the level):
 * level l is max(w >> l, 1) x max(h >> l, 1) texels, rows of ALIGN_UP(row bytes, 64), each level starting at a 256-byte aligned offset behind the previous one; level 0 is the resource pitch */
uint32_t agx_gen1_mip_pitch(const agx_gen1_texfmt *f, uint32_t w0, uint32_t lv);
uint64_t agx_gen1_mip_offset(const agx_gen1_texfmt *f, uint32_t w0, uint32_t h0, uint32_t lv);
uint64_t agx_gen1_mip_chain_bytes(const agx_gen1_texfmt *f, uint32_t w0, uint32_t h0, uint32_t levels);
/* D3D11-PATH D.12: the CPU-uploaded textures the constants-pool path builds.  The old class (at most AGX_GEN1_MAX_TEX per side) stays; a side up to AGX_GEN1_MAX_DIM is taken too when the
 * texture's pool storage (Morton levels + tag plane, as build_texture_one lays it out) fits AGX_GEN1_TEX_POOL_BUDGET, the room one texture has in the base constants pool (0x20000 behind the 0x5000
 * the first texture starts at).  DWM's D2D makes a 1024 x 1 BGRA8 texture with its full chain (11 levels, a few kilobytes): the per-side cap refused it and removed DWM's device. */
#define AGX_GEN1_TEX_POOL_BUDGET 0x1b000u
uint64_t agx_gen1_tex_pool_bytes(const agx_gen1_texfmt *f, uint32_t w, uint32_t h, uint32_t levels);
int agx_gen1_tex_buildable(const agx_gen1_texfmt *f, uint64_t w, uint32_t h, uint32_t levels);
/* D3D11-PATH D.12: the sampled colour texture with a mip chain that CheckResourceAllocationInfo / CreateHeapAndResource take (every level linear in the resource's own allocation): a colour format
 * (bw 0 in the table: the old `bw == 1` test matched no colour format, so every mipped colour texture was refused), 2..AGX_SCENE_MAX_MIPS levels, one slice, one sample, no render-target / depth /
 * UAV use, and agx_gen1_tex_buildable */
int agx_gen1_mip_texture_ok(const agx_gen1_texfmt *f, uint64_t w, uint32_t h, uint32_t depth_or_array, uint32_t mips, uint32_t samples, int rt_ds_uav);
/* D3D11-PATH D.14: CPU-uploaded textures too large for the constants pool are sampled IN PLACE, in the resource's own allocation, as macOS samples its linear and twiddled textures.
 * linear: one colour level (no block format, one slice) in the resource's linear rows: the texture state is the linear 2-D state (word 0 layout bits 4-5 = 0, row stride / 16 - 1 in the field
 *   depth_m1, no compression, no tag; hardware fact, the LinearRT read state of 086); Metal's linear row alignment is 16 bytes (deviceLinearTextureAlignmentBytes), the field is 14 bits.
 * twiddled: a mip chain or a block (BC) texture that does not fit the pool (block formats are twiddled-only on Apple GPUs, isTwiddledOnlyFormat).  The allocation holds the linear chain
 *   (what the CPU upload writes, agx_gen1_mip_offset) and, at agx_gen1_tex_tw_offset (0x4000-aligned, getBaseAlignment), the Morton storage + tag plane build_texture_one would put in the pool;
 *   the CPU upload re-twiddles every level it writes (agx_gen1_tex_tw_level, the swizzle macOS does in replaceRegion).  Which resources have it is a pure function of the shape, so the DDI's
 *   size rule, the upload and the generator agree without a flag. */
int agx_gen1_tex_inplace_linear(const agx_gen1_texfmt *f, uint32_t w, uint32_t h, uint32_t levels, uint32_t layers, uint32_t pitch, uint64_t size);
int agx_gen1_tex_inplace_tw(const agx_gen1_texfmt *f, uint64_t w, uint32_t h, uint32_t levels, uint32_t layers);
uint64_t agx_gen1_tex_tw_offset(const agx_gen1_texfmt *f, uint32_t w, uint32_t h, uint32_t levels);
uint64_t agx_gen1_tex_tw_alloc(const agx_gen1_texfmt *f, uint32_t w, uint32_t h, uint32_t levels);
int agx_gen1_tex_tw_level(const agx_gen1_texfmt *f, uint32_t w, uint32_t h, uint32_t levels, uint32_t lv, const uint8_t *lin, uint8_t *tw);
/* RETWBOX: only the box (x0, y0)-(x1, y1) of level lv, from rows at `src` (see agxumd_gen1.c); 0 = done, 1 = not applicable (run agx_gen1_tex_tw_level), -1 = does not fit */
int agx_gen1_tex_tw_box(const agx_gen1_texfmt *f, uint32_t w, uint32_t h, uint32_t levels, uint32_t lv, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, const uint8_t *src, uint32_t src_pitch, uint8_t *tw);
const agx_gen1_texfmt *agx_gen1_tex_format(uint32_t dxgi);           /* NULL: not a sampled format of the generator */
const agx_gen1_rtfmt *agx_gen1_rt_format(uint32_t dxgi);          /* NULL: not a render-target format of the generator */
const agx_gen1_rtfmt *agx_gen1_rt_format_abi(uint32_t abi);
/* MRT4U (CLIPMAT, capture g13_mrt4_unwritten3 / g13_mrt3_gap1): the FR2 colour mask word (rt0_mask bits 0..3 | rt0_written_ext << 4) of a pipeline whose program writes only the targets of `tmask`
 * (bit t = SV_Target t written) while targets 0..n-1 are bound with `dxgi[t]` (0 = no target).  A bound target takes bpp / 4 tile slots in order; the word is 0x1ffff minus the slots of the
 * unwritten targets, and a trailing unwritten run also clears every slot above it: RGBA32F + 3 x R32F with target 3 unwritten = 0x3f, 3 x R32F with target 1 unwritten = 0x1fffd.
 * 0 = no unwritten bound target / a format without a 4-byte slot size / more than 17 slots: the default word. */
uint32_t agx_gen1_mrt_cmask(unsigned n, const uint32_t *dxgi, unsigned tmask);
uint32_t agx_gen1_rt_abi(const agx_gen1_rtfmt *f);            /* FMTALLOC: the AGX_FMT_* id a target allocation / submit carries (an ext row: its class's proven id), 0 = none */
/* GG3R R.3: the generated render formats (independent of the AGX_GG_RTFMT bit; agx_gen1_rt_format returns them only with it): row i of the table and the rule row it builds (tests) */
struct agx3_rule_format;
struct agx_fmt_hw;
void agx_gen1_rule_from_hw(const struct agx_fmt_hw *h, struct agx3_rule_format *rule);   /* all fields but the name */
unsigned agx_gen1_ext_format_count(void);
const agx_gen1_rtfmt *agx_gen1_ext_format(unsigned i, struct agx3_rule_format *rule);
int agx_gen1_rt_size(const agx_gen1_rtfmt *f, uint32_t w, uint32_t h, agx_gen1_rtsize *out);   /* 0, or -1 for a size outside 1..MAX_DIM */
int agx_gen1_shared_state_words(uint32_t dxgi, uint32_t w, uint32_t h, uint32_t nocomp, uint64_t base, int write, uint32_t out[8], uint64_t *tag_out, uint32_t *tagoff_out);   /* SHAREDFLUSH T1: LOGREG words of a shared target's read / write state */
/* D3D11-PATH D.29: whether a colour target of this size is stored compressed (data + tag plane, compression marks in its read / store states).  A target with a side under 16 px is PLAIN
 * twiddled storage (the Morton layout of agx_fbc_plain_off over the same data plane, no tag plane is read or written, no compression marks), as Metal stores it: hardware fact, r2_clrsz_1x1 and the
 * 17x13 textures of corpus 2 are uncompressed (allocation in-word 11 bit 34 clear), and Mesa's ail does not compress a level under one 16x16 compression tile.  The allocation keeps the size rule
 * (agx_gen1_rt_size: data + tag) so the depth plane, the pre-fill and the heap sizes do not change. */
static inline int agx_gen1_rt_compressed(uint32_t w, uint32_t h) { return w >= 16 && h >= 16; }
/* TYPELESS2 (AGX_GG_TYPELESS2, G6DEC 2): a texture with Apple's PixelFormatView usage is never compressed, whatever its size: `nocomp` = 1 forces the plain twiddled form above (same allocation size, no tag plane read or written) */
static inline int agx_gen1_rt_compressed_nc(uint32_t w, uint32_t h, uint32_t nocomp) { return !nocomp && agx_gen1_rt_compressed(w, h); }
int agx_gen1_ms_size(const agx_gen1_rtfmt *f, uint32_t w, uint32_t h, uint32_t samples, agx_gen1_rtsize *out);   /* GG3M: the private multisample surface (py formats.ms_layout); 0 or -1 */
int agx_gen1_depth_size(uint32_t w, uint32_t h, agx_gen1_rtsize *out);
/* CAPTURE-G-GEN 9 (stencil): the depth(-stencil) formats of the generator.  1 = D32_FLOAT (depth32_float), 2 = a depth32_float + stencil8 allocation (Metal's Depth32Float_Stencil8, MTL 260,
 * r_dep_d32s8 / r_st_* / r3_st_*_store): D32_FLOAT_S8X24_UINT, and D24_UNORM_S8_UINT mapped onto it (the GPU has no 24-bit depth: macOS refuses Depth24Unorm_Stencil8 on this device, scene r_dep_d24s8;
 * the depth is stored at 32-bit float precision, more than D3D asks), with their typeless resource formats; 0 = not a depth format of the generator */
int agx_gen1_zs_class(uint32_t dxgi);
/* py formats.zls_layout: depth plane (data + tag) of a 4-byte target, then for class 2 the stencil plane (a 1-byte target: 128x128 tiles) at the depth allocation (rounded to 0x4000), the whole rounded to 0x4000 */
typedef struct agx_gen1_zls { uint32_t depth_data, depth_tag, stencil_off, stencil_data, stencil_tag, alloc; int stencil; } agx_gen1_zls;
int agx_gen1_zls_size(uint32_t dxgi, uint32_t w, uint32_t h, agx_gen1_zls *out);
uint64_t agx_gen1_depth_va(uint32_t rt_alloc);

/* DISPLAY.md 12.9 (LinearRT): a LINEAR colour render target, the layout the DCP scans as it is.  Rows of *pitch = align(w * bpp, 64) bytes (Metal's linear alignment is 16,
 * AGXG17XFamilyDevice deviceLinearTextureAlignmentBytes; 64 is the DCP's rule of agx_fflip_eligible), no tag plane.  *alloc = the larger of the compressed rule (agx_gen1_rt_size.alloc) and the
 * rows rounded up to 0x4000, so one allocation size serves both layouts of the same resource.  0, or -1 (no format / a size outside 1..MAX_DIM).
 * The descriptor form (AGXMetalG17X static analysis, PBEStateEncoderGen10::StateFields and TextureGen4::tpuState; getStride<Units 2> = bytesPerRow >> 4):
 * word 0 bits 0-3 dimension (2 = 2-D), bits 4-5 layout (0 linear, 2 the GPU-tiled layout of every generator target), no compression bits, no tag plane; the row pitch in 16-byte units minus one
 * in the field our states call depth_m1 (store state bits 108.., texture state bits 110..: the static analysis writes (stride16 - 1) << 44 / << 46 of qword 1 for layout 0 or 3). */
#define AGX_GEN1_TEX_TYPE_TEX2D_LINEAR 2u
int agx_gen1_linrt_size(const agx_gen1_rtfmt *f, uint32_t w, uint32_t h, uint32_t *pitch, uint64_t *alloc);

/* The compute texture path (agxumd_cfront.c, CAPTURE-G-COMPILER.md section 13): a sampled texture of the generator (agx_gen1_tex_format, levels of one CopyTextureRegion each or the texture's own
 * linear allocation) swizzled into the generator's GPU layout (Morton storage + the tag plane fill, py texstate.memory) in out->mem (malloc'ed, out->bytes), and its 32-byte state for that memory at
 * GPU VA `va`; the sampler word (agx3_sampler, as the D5 sampler array holds it) of a D3D12 sampler.  0, or -1 with the reason in why. */
typedef struct agx_gen1_tex_image { uint8_t *mem; uint32_t bytes; uint8_t state[32]; } agx_gen1_tex_image;
const char *agx_gen1_rendered_source_refusal(uint32_t dxgi, uint32_t w, uint32_t h, uint32_t mips, uint32_t layers);   /* D3D11-PATH D.7: NULL = a rendered (compressed) target of this shape can be sampled in place */
/* LINFIX.md: NULL = a LINEAR render target (LinearRT, agx_resource.linrt) of this shape is sampled in place with the linear read state (build_texture_one's linrt branch): a rendered-source shape
 * (agx_gen1_rendered_source_refusal), a 16-aligned pitch that covers a row and fits the 14-bit stride field (pitch / 16 - 1 at texture-state bit 110), rows inside `size` (0 = not checked).
 * No size limit of the constants pool: nothing is copied. */
const char *agx_gen1_linrt_source_refusal(uint32_t dxgi, uint32_t w, uint32_t h, uint32_t mips, uint32_t layers, uint32_t pitch, uint64_t size);
/* LINFIX.md: CreateShaderResourceView's test of a full view (all levels and slices) of a LINEAR-layout 2-D resource: 1 = the texture path builds it (the constants pool, a twiddled or linear
 * in-place form, or a LinearRT target sampled in place), 0 = a NULL view.  A LinearRT target is decided by agx_gen1_linrt_source_refusal alone: before LINFIX it fell through to the pool size rule
 * and a panel-sized one (3456x2234) became a NULL view that samples zeros (dwmh_panel_compose_l on agx-int-113). */
int agx_gen1_srv_full_view_buildable(uint32_t dxgi, uint64_t w, uint32_t h, uint32_t mips, uint32_t layers, uint32_t pitch, uint64_t size, int linrt);
int agx_gen1_tex_build(const agx_scene_texture *t, void *rd_user, int (*rd)(void *u, uint64_t va, size_t len, void *out), uint64_t va, agx_gen1_tex_image *out, char *why, size_t whycap);
int agx_gen1_sampler_state(const agx_scene_sampler *s, uint64_t *word, char *why, size_t whycap);
/* INTEGRATION.md 026: a RW texture (UAV) of a compute dispatch: the texels of its linear allocation in the uncompressed Morton storage (no tag plane) in out->mem (malloc'ed, out->bytes), the
 * uncompressed texture (read) state and the PBE write (image) state for that memory at GPU VA `va`; the write-back puts such an image (after the dispatch) into the linear rows through `wr`.
 * 0, or -1 with the reason. */
typedef struct agx_gen1_img_image { uint8_t *mem; uint32_t bytes; uint8_t rstate[32], wstate[32]; } agx_gen1_img_image;
int agx_gen1_img_build(const agx_scene_texture *t, void *rd_user, int (*rd)(void *u, uint64_t va, size_t len, void *out), uint64_t va, agx_gen1_img_image *out, char *why, size_t whycap);
int agx_gen1_img_writeback(const agx_scene_texture *t, const uint8_t *mem, uint32_t bytes, void *wr_user, int (*wr)(void *u, uint64_t va, size_t len, const void *in), char *why, size_t whycap);
/* reads `len` bytes at `va` from a buffer registered with agx_gen1_register_buffer (u = the agx_gen1) */
int agx_gen1_read(void *u, uint64_t va, size_t len, void *out);
int agx_gen1_write(void *u, uint64_t va, size_t len, const void *in);     /* the same allocations, written (the RW texture write-back, INTEGRATION.md 026) */

/* The build alone, without memory: runs the port for `sc` with the pack and returns the pool images (for tests and tools). 0, or -1 with the reason in why. */
#define AGX_G1_NROLE 40u
typedef struct agx_g1_pool {
    uint64_t va;
    uint32_t size;                    /* the pool's size in the layout */
    uint32_t mapped;                  /* bytes of the segment that maps it */
    uint32_t kind;                    /* AGX_RPL_SEG_* */
    int present;                      /* a segment of the container (DRVPOOL58 is none) */
    uint8_t *data;                    /* size bytes, malloc'ed */
    uint32_t lo, hi;                  /* span of the written bytes */
    int written;
} agx_g1_pool;
/* PERF.md section 8 (switch AGXUMD_GENARENA / HKLM\SOFTWARE\AgxUmd\GenArena bit 0, default 0): the generator object keeps the big per-pass buffers (pool images and their write maps, the item
 * scratch, the control stream, the per-draw tables, the scene) from one pass to the next instead of a fresh calloc / malloc and free each time.  A pool buffer goes back zeroed over the span the pass wrote
 * ([lo, hi)), so a reused buffer is all zero like a calloc'ed one: the same bytes.  NULL arena = the old allocation per pass. */
typedef struct agx_g1_arena agx_g1_arena;
agx_g1_arena *agx_g1_arena_create(void);
void agx_g1_arena_destroy(agx_g1_arena *ar);
typedef struct agx_g1_image {
    agx_g1_arena *arena;              /* set by the caller before agx_g1_build_multi (kept by it); NULL = none */
    agx_g1_pool pool[AGX_G1_NROLE];
    uint32_t nseg;
    uint8_t user[AGX_USER_BLOCK_BYTES];
    uint32_t stream_pool;             /* index of the stream's pool in pool[] */
    uint32_t state_pool, shaders_pool;
    uint32_t pass_form;               /* PERF.md 11.7: 0 = generic first-use pass programs, 1 = the history (later-pass) form of a dual pack, 2 = that with the format's own background colour pack */
    uint32_t d0c8;                    /* P9HANG.md round 8 (D0C8): D0 +0xc8 / +0xcc / +0xd0 were written, 0 = left zero */
    uint32_t fail_kind, fail_draw;    /* GG3L (spec L.1): set by a refusal of agx_g1_build_multi: AGX_G1F_DRAW (fail_draw = the draw), AGX_G1F_SPLIT (the first draw over a count limit), else AGX_G1F_PASS (0) */
    uint32_t tile_tpr_x;              /* P9HANG.md round 8 (TileTpr): the specTPR X the tile-program ESL blocks of this pass were raised to, 0 = untouched */
    uint32_t set_refused;             /* CHAINBLOB: the build was refused only because the layout does not fit the pool set asked for (cfg->set): AGX_GEN_E_NOSET */
    uint32_t set_why;                 /* DWMCHAIN: with set_refused, why: AGX_G1_NOSET_* */
} agx_g1_image;
int agx_g1_build(const agx_progpack *pp, const agx_scene *sc, const agx_gen1_config *cfg, void *rd_user, int (*rd)(void *u, uint64_t va, size_t len, void *out), agx_g1_image *img, char *why, size_t whycap);
/* Several shader pairs in one pass: packs[0] is the pack of draw 0's pipeline, packs[1..npack) the packs of the other pairs; pipe_pack[i] = index of the pack of scene pipeline i (< npack).  Every
 * change of pack between two draws starts a launch group of its own (MULTIDRAW.md part 3); pipe_pack NULL = one pack, shader pairs must be equal (agx_g1_build). */
int agx_g1_build_multi(const agx_progpack *const *packs, uint32_t npack, const uint8_t *pipe_pack, const agx_scene *sc, const agx_gen1_config *cfg, void *rd_user, int (*rd)(void *u, uint64_t va, size_t len, void *out),
                       agx_g1_image *img, char *why, size_t whycap);
void agx_g1_image_free(agx_g1_image *img);

/* index-list trailer: buffer extent in words minus one, for a draw whose index address is offset_bytes into a buffer of buffer_bytes (P: g_e_multidraw_idx, CAPTURE-G-GEN.md) */
uint32_t agx_g1_index_trailer_m1(uint32_t buffer_bytes, uint32_t offset_bytes);

/* IndexExtra.output_class for a vertex-output count (captured points only); 0, or -1 for a count no capture settles */
int agx_gen1_output_class(uint32_t outputs, uint32_t *cls);
const char *agx_gen1_topology_name(uint32_t topology);     /* LINES.md: AGX_TOPO_* name for logs */

#ifdef __cplusplus
}
#endif
#endif /* AGXUMD_GEN1_H */
