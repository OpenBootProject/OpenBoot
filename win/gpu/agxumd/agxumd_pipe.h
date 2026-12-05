// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_pipe.h - generator v2: the pipeline-side words of a draw derived from what the compiler returned and from the D3D12 state, instead of taken from the template pack.
 * Portable C, no Windows headers.
 *
 * What the pack of a scene class holds for the pipeline (BLOBPACK.md section 7 and the items) and where this module takes the value from now:
 *   vertex launch words (flag word, word 2, outputs word, tail word)   <- vertex output count (compile key: base varyings), constants of the class (corpus census of 230 pipelines)
 *   fragment record words (w0, w1 = cf count / has-cf, w3, w4, w6)       <- the pixel program's interpolation list (agx3c_result.varying), constants of the class
 *   CF binding table record (USC)                                       <- the same list; shapes with a capture are P, the rest H (flagged in agx_pipe_out.unproven)
 *   ldshdr size-class byte of the vertex / fragment ESL block           <- compiled code record size (agxgen s1.size_class)
 *   vertex ESL block (uniform window U0..U<n>) + the vs_const table     <- the binding contract (agx3_binding.h): U0/8 VB, U2/8 U4/8 U6/8 CBV, U8 first vertex, U9 base instance
 * What stays templated (no rule in the corpus): the ESL tail blocks (cluster helper call, stack sizes), the pass programs, the VA-0 table template, the program-property words of the user block
 * (uma3d, uma_ta, f838, bgword, pbgword: keyed by the ESL blocks in the census), the scene constants block and the two D0 tables.
 */
#ifndef AGXUMD_PIPE_H
#define AGXUMD_PIPE_H

#include <stddef.h>
#include <stdint.h>
#include "agxumd_progpack.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_PIPE_MAX_VARYING 32u
#define AGX_PIPE_CF_MAX 0x400u            /* bytes of a derived CF table record */
#define AGX_PIPE_UNI_WORDS_MIN 4u         /* the pack's own vertex ESL block loads U0..U3 */
#define AGX_PIPE_UNI_WORDS_MAX 10u        /* U0..U9 (agx3_binding.h) */
#define AGX_PIPE_UNI_WORDS_XL 32u         /* BINDLIM: U0..U31 (vertex b3..b13 = U10/8..U30/8); the table at vs_const + 0x20 holds U2..U31 (0x78 bytes) */
#define AGX_PIPE_FS_ESL_MAX 512u          /* D3D11-PATH D.14: the longest pixel ESL block the CBV derivation takes (the Load pass form of 384 bytes: head, end, tail program) */
#define AGX_PIPE_FS_UNI_WORDS 8u          /* pixel window U0..U7 (agx3_binding.h AGX3_PS_UNI_WORDS): U0..U3 from [D5 + 0xb80], U4..U7 = the pixel CBV pairs from the ETAB record below */
#define AGX_PIPE_FS_ETAB_OFF 0x200u       /* offset in the ETAB pool of the fs_const record the pixel ESL block loads (free in every pack on hand: items at 0..0x140, 0x180..0x1c0, 0x300..) */
#define AGX_PIPE_FS_ETAB_LEN 0x80u        /* record size (P: r_tex_cube fs_const, 0x80 bytes, u16 size at +0) */
#define AGX_PIPE_FS_TABLE_OFF 0x20u       /* the four CBV words at +0x20 of the record (P: r_tex_cube) */
#define AGX_PIPE_FS_TABLE2_OFF 0x30u      /* P9HANG round 4 (shader override .uni): the second four words (U8..U11) at +0x30 of the same record, loaded through a third pair (r4:r5) */
#define AGX_PIPE_FS_UNI_WORDS_X 12u       /* P9HANG round 4: the 12-word pixel window U0..U11 (Apple's k16: 4 binding words + 8 constant words, reply id 1 = 12) */
#define AGX_PIPE_FS_UNI_WORDS_XL 32u      /* P9HANG round 11: the 32-word pixel window U0..U31 (Apple's dwm9lit: 4 binding words + 28 constant words) */
#define AGX_PIPE_FS_TABLE3_OFF 0x10u      /* P9HANG round 11 / 12: the 32-word window's pair names record + 0x10; U4..U31 sit at +0x10..+0x7f (Apple's descending lddev form, round 12) */
#define AGX_PIPE_FS_OVR_UNI_MAX 28u       /* override words for U4..U31 (1..4: 8-word window, 5..8: 12-word, 9..28: 32-word) */

typedef struct agx_pipe_varying { uint32_t slot, location, component, mode, cf; } agx_pipe_varying;   /* mode 0 smooth, 1 flat, 2 noperspective; cf = the pixel program's cf register (all smooth: cf = slot) */   /* agx3c_result.varying[] */

typedef struct agx_pipe_in {
    /* vertex stage */
    uint32_t vs_record_size;              /* compiled code record */
    uint32_t vs_hwlayer;                  /* LAYERED4 GSLAYERHW: 1 = the last of vs_nouts is the hardware layer slot (not a varying; PppOs unk_19 = 3) */
    uint32_t vs_psize;                    /* GSPOINT POINTS: 1 = output 4 of vs_nouts is the point size (a point-list pipeline; not a varying) */
    uint32_t vs_sizes_x;                  /* LINKAGE2 VSEXP: the vertex ESL sizes word (specTPR) X = (staging words + 1) >> 1 of a general vertex program with one staging word per output (0 = the template word kept) */
    uint32_t vs_nouts;                    /* outputs including the 4 position components: 4 + components of the varyings of the base (4 / 6 / 8 / 10) */
    uint32_t vs_uni_words;                /* uniform words the vertex ESL block loads: 4 (U0..U3) or up to 10; 0 = 4 */
    uint32_t vs_vpslot;                   /* GEO4 (VPARRAY): the last of the vs_nouts outputs is the viewport select (g10_vp_psread: outputs 6 = 4 position + 1 flat varying + 1 select) */
    uint32_t fs_vpread;                   /* GEO4 (VPARRAY): the pixel program reads the viewport index (a flat varying): fragment record word 4 bit 6 (g10_vp_psread 0x1000040; g8_viewports, no read: 0x1000000) */
    /* fragment stage */
    uint32_t fs_record_size;
    uint32_t fs_nvarying;                 /* agx3c_result.nvarying (interpolation slots, 1 per component) */
    agx_pipe_varying fs_varying[AGX_PIPE_MAX_VARYING];
    uint32_t fs_nouts;                    /* render targets written (informational: the class is one target) */
    /* program properties of the pool request (agxumd_props.h, PROGRAM-PROPS.md section 4); props_valid = 0: the pack's own uma words are used */
    uint32_t props_valid;
    uint32_t vs_frame_words, fs_frame_words;   /* agx3c_result.frame_words: per-thread stack frame in 32-bit words (reply fields 41 / 14 = 4 * words) */
    uint32_t vs_stack_bytes, fs_stack_bytes;   /* reply fields 42 / 38 (stack bytes: base, per call level): 8 for a program with a call stack, 0 for none; any value 1..128 gives the same words */
    uint32_t fs_info0;                         /* fragment info field 0 (variant +0x1004): interpolated input registers; 0 = none */
    uint32_t fs_uni_words;                     /* 0 = the pack's own pixel ESL block; AGX_PIPE_FS_UNI_WORDS = the pixel program reads a constant buffer (U4..U7 loaded from the ETAB record) */
    /* blending (BLEND.md): fs_blend_key = the pipeline has a blend state or a write mask (the pass type and the colour mask of the fragment record follow it); fs_blend_tile = the compiled program reads
     * the tile colour (agx3c_result.blend_tile): pass type Translucent; fs_blend_const = the equation reads the blend constant (agx3c_result.blend_const): the pixel ESL block is the captured
     * r_bl_const block; fs_write_mask = the colour write mask of render target 0 (0 = all four) */
    uint32_t fs_blend_key, fs_blend_tile, fs_blend_const, fs_write_mask;
    uint32_t fs_speclm;                        /* MSAA6 B1 (MSSTORE2): byte 7 of the pixel block's specLM word (Apple 0x10 for the 4x 3-target pass, donor 0x08); 0 = the template's byte */
    uint32_t fs_bcwin;                         /* MSBCWIN (MSAABC): the blend-constant pipeline takes the window block (set by the front: bit on and a 4x or single-target pipeline); 0 = the r_bl_const block */
    uint32_t fs_ms_w6;                         /* MSBLW6 (MSAA-DECODE.md 2.2): 4x pipeline that reads the tile: PppFs w6 = this (Apple 1), w4 |= 0x40; 0 = off */
    /* the general pixel texture path (agx3c_result.ps_gentex): the generator builds the texture-state / sampler arrays by register, the default Load sampler at fs_load_sampler */
    uint32_t fs_gentex, fs_load_sampler;
    uint64_t fs_smp_used;                      /* bit n: the pixel program names sampler s<n> (agx3c_result binding class 5); 0 = unknown (every bound sampler is built) */
    uint32_t fs_tex_reg1, fs_smp_reg1;         /* D.25: the template program's t / s register + 1 (0 = unknown: register 0, or the one bound register) */
    uint32_t fs_has_tex;                       /* agx3c_result.has_tex: the program samples; its coordinate varying (slots 1, 2) is NOT in the compiler's list (INTEGRATION.md 021) */
    uint32_t fs_ustage_end;                    /* P9HANG.md round 2: agx3c_result.ustage_end of the pixel program; its LDSHDR sizes word (op16926) gets byte 1 = ustage_end >> 3 (the compute rule, IMGSTORE.md 6; pixel captures rb_dpre_b_1080p / g_r_tex9: U0..U7 staged, byte 1 = 1); 0 = the template's byte */
    uint32_t fs_stack_old;                     /* agx-tex8c: fs_stack_bytes is the agx-int-138 constant (AGXUMD_FSSTACK_OLD=1); only for the log line */
    uint32_t fs_spectpr_old;                   /* the research notes Q2 (agx-tex8c): 1 = the agx-int-138 sizes word (texture bit 0x40 forced, byte 1 = min(ustage_end >> 3, 8)); 0 = the specTPR rule X = (ustage_end + 1) >> 1 at bit 6 */
    uint32_t fs_tex_bit;                       /* D3D11-PATH D.27: set the texture bit (0x40) of the block's op16926 word: a sampling program derived from a template without it for a textured pass (the textured Load class) */
    uint32_t fs_rt_cmask;                      /* MRT4U (CLIPMAT): the whole FR2 colour mask word (rt0_mask | written ext << 4) of a pipeline with bound targets the program leaves unwritten; 0 = the default word (agx_gen1_mrt_cmask) */
    uint32_t fs_rt0_unwritten;                 /* MSAADEC203 (MSWM0): the pixel program writes no component of target 0 while it is bound: FR2 rt0_mask 0, written ext 0 (oracle wm0) */
    uint32_t fs_ms_loop;                       /* MSLOOP4: agx3c_result.ms_loop = the pixel program has the 4x per-sample loop frame: PppFs w6 = 3 (CAPTURE-P9-DIFF 5: a program with a backward branch), PppOs unk_19 4, user +0x64d / +0x838 (g10_ms4_psatom) */
    uint32_t fs_depth_out;                     /* CAPTURE-G-COMPILER 19: agx3c_result.ps_depth_out = the program has the depth frame (op622): PunchThrough + flag_26, conservative depth 0, the coverage ESL words 0x47 / 0x97 */
    uint32_t vs_tex, vs_ntex, vs_nsmp;         /* CAPIMPL2 (agx3c_result.vs_tex, the dense map's counts): the vertex program samples: the D0 table form with entries 0 / 1 = the state / sampler arrays behind it (g4_vtex_* C) */
    uint32_t fs_ps_imgf;                       /* G7IMPLB2 (AGX_GG_PSUAVF): the window form of the RW textures (AGX3_PSF_*: early / write-only / atomic / plain) */
    uint32_t fs_ps_img;                        /* CAPIMPL5: the pixel program's RW textures (agx3c_result.ps_img): D5 block of agx_gen1_psuav_tex_d5, U4..U7 = the write-state / sampler pairs */
    uint32_t fs_psuav;                         /* PSUAV (CAPIMPL P1): agx3c_result.ps_uav: bit 0 side effects (+0x645 = 1), bit 1 early-test frame (FR2 pass type 3, flag_26 0, conservative depth 3; g4_psuav_store_e C) */
    uint32_t fs_zero_word;                     /* INTEGRATION.md 015 / 026: agx3c_result.ps_zero_word = the program has the discard frame: 8-word window block with the 0x27 / 0x97 words, PunchThrough (no U8 since 026) */
    /* the pixel constant-data buffer (agx3c_result binding class 6, CAPTURE-G-COMPILER.md section 16): local constant tables of the program, read through pixel CBV slot b<fs_const_slot>
     * (U(4 + 2 n)/8); the generator places the words in the constants pool and points that pair of the pixel window at them; fs_const_words = 0: none */
    uint32_t fs_const_slot, fs_const_words;
    uint32_t fs_const_data[64];
    /* P9HANG.md round 9 (UMD knob LoadApple): the ESL blocks of a pipeline derived from the Load template in the form of Apple's Load pass (= its Clear pass): bit 0 the vertex launch block
     * without the donor's tail, bit 1 the pixel block without the tail and with the Clear end word; 0 = the Load template's form */
    uint32_t load_apple;
    /* P9HANG.md round 4 (shader override `<hash>.ps.uni`): words for U4.. of the pixel window in place of the pixel CBV pairs (Apple's preloaded constants, `agc.main.constant_program`);
     * 1..4 words = the 8-word window with these words in the ETAB table, 5..8 words = the 12-word window (a third pair r4:r5 at the table + 0x10, rld r18..r21, moves U8..U11); 0 = none */
    uint32_t fs_pre_empty;             /* P9HANG.md round 12: the pixel program's preamble (code record +0x40) is empty (`0e 00`: the override's .pre): the ESL end gets no op610 copy */
    uint32_t fs_uni_ovr_n;
    uint32_t fs_uni_ovr[AGX_PIPE_FS_OVR_UNI_MAX];
    uint32_t fs_xl;                    /* BINDLIM: the pixel program reads a CBV b2..b13: the 32-word window block (U4..U31 from the fs_const record + 0x10), the generator writes the draw's words there */
} agx_pipe_in;

typedef struct agx_pipe_out {
    uint32_t vs_flag_word, vs_word2, vs_outputs_word, vs_tail_word;
    uint32_t fs_w0, fs_w1, fs_w3, fs_w4, fs_w6;
    uint32_t vs_vpslot;                   /* GEO4: copy of agx_pipe_in.vs_vpslot */
    uint32_t smooth_comps;                /* components the pixel program interpolates (smooth) */
    uint32_t flat_comps, nop_comps;       /* flat / noperspective components: the PPP varying counts word (gen1) takes smooth = outputs - 4 - flat - nop */
    uint32_t cf_count;
    uint32_t wfrag;                       /* FRAGW: the table has the W entry behind the z entry (varyings from cf1 without a smooth one): the PPP fragment record's binding count is cf_count */
    uint32_t cf_len;
    uint8_t cf_record[AGX_PIPE_CF_MAX];
    uint32_t vs_uni_words;
    uint32_t fs_uni_words;
    uint32_t fs_blend_const;              /* the pixel ESL block is the blend-constant one */
    uint32_t fs_blend_win;                /* round 28: the blend constant arrives through the 8-word window block (U4..U7 = the clamped constants of the fs_const record), not r_bl_const's D5 slot */
    uint32_t fs_sp_valid, fs_sp_lo, fs_sp_hi, fs_sp_x;   /* agx-tex8c: the pixel pipeline's specTPR bytes (lo, hi) and X = lo >> 6 | hi << 2 after the pass */
    uint32_t fs_end_empty;              /* P9HANG.md round 12: the pixel ESL end was cut to op14763 + `0e 00` (fs_pre_empty) */
    uint32_t fs_sizes_b1;                 /* P9HANG.md round 2: byte 1 of the pixel sizes word written from fs_ustage_end (0 = the template's byte kept) */
    uint32_t unproven;                    /* bit 3: the blend-constant ESL block (the captured r_bl_const block verbatim, but the D5 slot / ETAB record placement is the generator's choice: H), bit 0: CF table shape without a capture, bit 2: pixel ESL window with the CBV table (no capture of a pixel program reading a device pointer from it: g_c_fsbuf), bit 1: vertex ESL window beyond U3 (rld count 4 / 3 pairs: the compute forms, no render capture) */
    char note[160];
} agx_pipe_out;

/* The pure derivation (no pack needed).  0, or -1 with the reason in why (a shape outside the rules: not guessed). */
int agx_pipe_derive(const agx_pipe_in *in, agx_pipe_out *out, char *why, size_t whycap);

/* py vertex_launch outputs word: n | n << 8 (VERTEX.md section 4; the four captured bases 4 / 6 / 8 / 10 outputs = 0x404 / 0x606 / 0x808 / 0xa0a) */
uint32_t agx_pipe_outputs_word(uint32_t nouts);
/* py s1.class_byte: 0x40 | min(3, size / 128 - 1) << 3; 0 for a record size that is not a multiple of 0x40 of at least 0x80 */
uint32_t agx_pipe_class_byte(uint32_t record_size);

/* Derive and apply to an OPENED pack (single pipeline launch): pipeline words, CF table item bytes, ldshdr class bytes of both ESL blocks, the vertex ESL block with the uniform window.  The code
 * records of the pack's pipeline must already be the compiled ones (agx_gen1_add_pack_ex) or `in` must carry the donor's sizes.  0, or -1 with the reason in why; *out gets the derivation. */
int agx_pipe_apply(agx_progpack *pp, const agx_pipe_in *in, agx_pipe_out *out, char *why, size_t whycap);

/* The vertex ESL block for a uniform window of n words (4..10) from the template block of the pack (160 bytes: two address pairs, two rld, the block of the class, 4 moves, the end program).
 * Writes the new block (length *len) into out (cap bytes).  For n > 4 a third address pair (the second half of the uniform table) is added: the relocation sites of the block become
 * [descriptor pair @0, table pair @16, table pair 2 @32 (table + 0x10), ldshdr @ the template's offset + 24]; for n == 4 the result equals the template.  0, or -1 with the reason. */
int agx_pipe_vs_esl(const uint8_t *tpl, uint32_t tpl_len, uint32_t n, uint8_t *out, uint32_t cap, uint32_t *len, char *why, size_t whycap);

/* the vs_const table (the 32 bytes at +0x20 of the record): U2..U9 of the window `uni` (AGX_BIND_UNI_WORDS words of agx_bind_vs_uniforms; U0/U1 are loaded from D0, not from here) */
#define AGX_PIPE_UNI_TABLE_OFF 0x20u

/* The pixel ESL block with the 8-word window (see agx3_binding.h "fragment stage: constant buffers"): from the pack's block, plain (96 bytes, no window) or textured (144 bytes, D5 pair + rld + U0..U3
 * moves), it builds the shape of the captured r_tex_cube block (176 bytes): D5 pair r2:r3, ETAB pair r14:r15, `rld r10 <- [r2] n=4`, `rld r14 <- [r14] n=4`, the template's body, moves U0..U7 = r10..r17,
 * the end program.  Sites of the new block: [D5 pair @0, ETAB pair @16, ldshdr @ +48 (plain) / +24 (textured) of the template's].  *shdr_delta = that shift, *had_d5 = the template already had the D5 pair.
 * 0, or -1 with the reason. */
int agx_pipe_fs_esl_ex(const uint8_t *tpl, uint32_t tl, int discard, uint8_t *out, uint32_t cap, uint32_t *len, uint32_t *shdr_delta, int *had_d5, char *why, size_t whycap);
int agx_pipe_fs_esl(const uint8_t *tpl, uint32_t tl, uint8_t *out, uint32_t cap, uint32_t *len, uint32_t *shdr_delta, int *had_d5, char *why, size_t whycap);
/* P9HANG.md round 4: agx_pipe_fs_esl_ex with a window of nwin words (AGX_PIPE_FS_UNI_WORDS or AGX_PIPE_FS_UNI_WORDS_X); the 12-word block has a third pair at +32 (r4:r5, its site's target is
 * AGX_PIPE_FS_ETAB_OFF + AGX_PIPE_FS_TABLE2_OFF), a third rld r18..r21 <- [r4] and the moves U0..U11 = r10..r21; the body moves to +72 instead of +48 */
int agx_pipe_fs_esl_win(const uint8_t *tpl, uint32_t tl, int discard, uint32_t nwin, uint8_t *out, uint32_t cap, uint32_t *len, uint32_t *shdr_delta, int *had_d5, char *why, size_t whycap);
/* D3D11-PATH D.27: the offset of the op16926 word (`x7 00 00 0d`; bit 0x40 of x7 = the program samples a texture) of a pixel ESL block, before its end program; -1 = none */
int agx_pipe_fs_esl_tex_word(const uint8_t *b, uint32_t len);
/* the research notes Q2 item 2 (agx-tex8c): the pixel pool-request inputs fs_stack_bytes (reply ids 42 / 38) = 4 x ustage_end (the staging bytes); old = the agx-int-138 constant (8 for a textured class, 0 otherwise) */
uint32_t agx_pipe_fs_stack_bytes(uint32_t ustage_end, int textured_class, int old);
/* The pixel ESL block of the captured r_bl_const (esl/127b8831193ec6dd, 240 bytes, verbatim): address pairs r2:r3 (D5, loads 4 words at pair + 0x20 = D5 + 0xba0 -> U0..U3) and r14:r15 (ETAB fs_const record + 0x20, one
 * word -> U7), a preamble tail that copies the saturated red / green / blue into U4 / U5 / U6 (the words a blending program reads), the class block and the end program.  Sites of the block: [D5 pair @0,
 * ETAB pair @16, ldshdr @56].  Writes the block into out; *shdr_off = 56.  0, or -1 when cap is too small. */
#define AGX_PIPE_FS_ESL_BLEND_LEN 240u
#define AGX_PIPE_FS_ESL_BLEND_SHDR 56u
int agx_pipe_fs_esl_blend(uint8_t *out, uint32_t cap, uint32_t *len, uint32_t *shdr_off, char *why, size_t whycap);
/* the fs_const record: u16 size at +0, the four CBV words U4..U7 of the draw's pixel window at +0x20 */
void agx_pipe_fs_table(const uint32_t fs_uni[AGX_PIPE_FS_UNI_WORDS], uint8_t *record, uint32_t record_len);
/* P9HANG.md round 4: the override words (fs_uni_ovr) over the table: word i at +0x20 + 4 i (U4 + i; round 12: with n > 8, the 32-word window, word i at +0x10 + 4 i), n <= AGX_PIPE_FS_OVR_UNI_MAX; n = 0 leaves the record as it is */
void agx_pipe_fs_table_ovr(const uint32_t *words, uint32_t n, uint8_t *record, uint32_t record_len);
void agx_pipe_uni_table(const uint32_t uni[10], uint32_t words, uint8_t *record, uint32_t record_len);
/* BINDLIM: the 32-word vertex window's table: U2..U9 from uni, U10..U31 from unix (22 words) at vs_const + 0x20 + 4 (i - 2); -1 when the record is shorter than 0x98 bytes */
/* CAPIMPL (AGX_GG_CAPIMPL, G4DEC 1e): the 32-word vertex window from the per-launch D0 table (D0 + 0xa0 + 8 e = U2e / U2e+1, 16 entries); agx_pipe_d0_table_xl writes entries 1..15 */
#define AGX_PIPE_D0_TABLE_XL_LEN 0x80u
int agx_pipe_vs_esl_d0(const uint8_t *tpl, uint32_t tpl_len, uint8_t *out, uint32_t cap, uint32_t *len, char *why, size_t whycap);
void agx_pipe_d0_table_xl(const uint32_t uni[10], const uint32_t unix_[22], uint8_t tab[AGX_PIPE_D0_TABLE_XL_LEN - 8]);
int agx_pipe_uni_table_xl(const uint32_t uni[10], const uint32_t unix_[22], uint8_t *record, uint32_t record_len);

#ifdef __cplusplus
}
#endif
#endif
