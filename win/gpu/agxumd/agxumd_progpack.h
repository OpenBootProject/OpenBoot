// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_progpack.h - the program pack ("blobpack", format version 1, agxgen tools/agxgen/BLOBPACK.md) in C: parse and validate the file, place an item at the layout's VAs and
 * apply its relocation sites, expose the holes, the pipeline words and the program-property words.  Portable C, no Windows headers.
 *
 * The pack is an offline file (captured program heaps and driver tables inside): it comes from disk, so it is UNTRUSTED input.  agx_pp_open checks, before anything is handed out:
 * magic / version / header size, file size, the CRC-32 of [0x18, size), the section table (eight known sections, each inside the file, record sections an exact multiple of
 * their record size, the counts equal), the string table (starts with a NUL, ends with a NUL), every string offset (inside the table, NUL terminated), the item records (payload
 * range inside the payload section, payload CRC, unique local names, site / hole ranges inside their tables), every site (inside its item with the width of its form, a known
 * form, a record reference naming an item whose range contains the referenced offset), every hole (inside its item), the pipeline table (item names that exist) and the
 * property table.  Nothing in the file is trusted after that for more than what these checks say; agx_pp_place checks the caller's resolver answers too.
 *
 * Relocation encoders: the core's pure encoders of win/gpu/agxkmd/core/agx_render_replay.c are used unchanged (agx_esl_pair_set, agx_rpl_shdr_set, agx_rpl_jmp_set); the q64 and sh4 forms
 * are the two plain word updates the core's agx_rpl_apply does inline.  The semantics are those of the Python reference (container.PUT): a q64 site is REPLACED by the address
 * (BLOBPACK.md says "keeps its high bits / bias"; container.q64_put overwrites the 64-bit word, and the payloads of all packs on hand hold only the canonical address there: the
 * test compares with the Python placement), an sh4 site replaces the 40-bit field and keeps the other bits.
 */
#ifndef AGXUMD_PROGPACK_H
#define AGXUMD_PROGPACK_H

#include <stddef.h>
#include <stdint.h>
#include "agxumd_props.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_PP_NONE 0xffffffffu
#define AGX_PP_FORM_Q64  0u
#define AGX_PP_FORM_ESL  1u
#define AGX_PP_FORM_SH4  2u
#define AGX_PP_FORM_SHDR 3u
#define AGX_PP_FORM_JMP  4u
#define AGX_PP_SITE_TARGET 1u      /* flags: target present */
#define AGX_PP_SITE_PARAM  2u      /* the layout chooses the target pool (the pack's target offset is the capture's) */
#define AGX_PP_SITE_RECORD 4u      /* record reference */

#define AGX_PP_MAX_ITEMS 512u      /* limits of this reader (the packs on hand have 20) */
#define AGX_PP_MAX_SITES 8192u
#define AGX_PP_MAX_HOLES 1024u
#define AGX_PP_MAX_PIPES 8u
#define AGX_PP_MAX_PROPS 512u
#define AGX_PP_MAX_ROLES 64u

typedef struct agx_pp_item {
    const char *local, *name, *family, *kind, *tag, *role, *why;     /* into the pack image; why may be "" */
    uint32_t offset;                      /* inside its role's allocation (the donor's) */
    uint32_t length;
    uint32_t donor_length;                /* the pack's own length: a compiled code record replaces `length`, the donor's targets keep this range */
    const uint8_t *payload;               /* canonical frame, holes as in the donor */
    uint32_t first_site, n_sites, first_hole, n_holes;
} agx_pp_item;

typedef struct agx_pp_site {
    uint32_t offset, form, flags, target, ref_off;
    const char *role;                     /* role of the target */
    const char *ref;                      /* store name of the referenced record item (flag RECORD) else NULL */
    int32_t ref_item;                     /* index of that item (flag RECORD) else -1 */
} agx_pp_site;

typedef struct agx_pp_hole { uint32_t offset, length; const char *kind; } agx_pp_hole;
typedef struct agx_pp_role { const char *name; uint64_t gpu, size; } agx_pp_role;

typedef struct agx_pp_pipe {
    uint32_t index, flags;                /* bit 0 has a fragment record, bit 1 the fragment record has CF bindings */
    uint32_t vs_block_offset, vs_flag_word, vs_word2, vs_outputs_word, vs_tail_word;
    uint32_t fs_block_offset, fs_words[7], fs_cf_count, fs_cf_va_low;
    int32_t vs_esl, fs_esl, vs_code, fs_code, cf_table, vs_const;     /* item indices, -1 = none */
    uint32_t vc_hwlayer;                  /* LAYERED4 GSLAYERHW: the vertex program's last output is the hardware layer: not in the PPP varying counts, PppOs unk_19 = 3 */
    uint32_t vc_psize;                    /* GSPOINT POINTS: 1 = the vertex program's output 4 (after position) is the point size: not in the PPP varying counts, PppOs output_select.point_size = 1 (r_points) */
    uint32_t vs_vpslot;                   /* GEO4 (VPARRAY): 1 = the vertex program's LAST output is the hardware viewport select (counted in the outputs word, not a varying): PppOs unk_19, the varying counts take it off, a viewport array + scissor pair per draw */
    uint32_t vc_wfrag;                    /* FRAGW (derived pipelines only): the CF table has the W entry without a smooth varying: gen1 writes the PPP fragment binding count fs_cf_count, not the vertex formula */
    uint32_t vc_flat, vc_nop;             /* derived pipelines only (agx_pipe_apply): flat / noperspective varying components of the PPP varying counts word; 0 for a pack's own pipelines */
} agx_pp_pipe;

typedef struct agx_pp_prop { const char *group, *key, *field; uint64_t value; } agx_pp_prop;

typedef struct agx_progpack {
    const uint8_t *img;
    size_t len;
    const char *key;                      /* the key text (NOT NUL terminated: key_len bytes) */
    uint32_t key_len;
    uint32_t inline_end;
    const char *donor;
    uint32_t nitems, nsites, nholes, nroles, npipes, nprops;
    agx_pp_item *items;
    agx_pp_site *sites;
    agx_pp_hole *holes;
    agx_pp_role *roles;
    agx_pp_pipe pipes[AGX_PP_MAX_PIPES];
    agx_pp_prop *props;
    /* generator v2 (agxumd_pipe.c): bytes the derivation put in place of items of the image, owned by the pack and freed with it; vs_uni_words = uniform words (U0..) the vertex ESL block
     * loads (0 = the pack's own block, unchanged); the table of the draw's U values is written at vs_uni_off of the vs_const item */
    uint8_t *owned[8];
    uint32_t nowned;
    uint32_t vs_uni_words;
    uint32_t vs_d0_table;                 /* CAPIMPL: the 32-word vertex window is loaded from the per-launch D0 table (agx_pipe_vs_esl_d0): the generator writes U2..U31 at D0 + 0xa8.. (0x80-byte cells) */
    uint32_t vs_tex, vs_ntex, vs_nsmp;    /* CAPIMPL2: agx_pipe_in.vs_tex / vs_ntex / vs_nsmp: D0 = head, table (entries 0 states, 1 samplers, 2.. the words 4 up), states, samplers + the Load sampler (element vs_nsmp) */
    uint32_t fs_ps_imgf;                  /* G7IMPLB2: agx_pipe_in.fs_ps_imgf (AGX3_PSF_* window form of the RW textures; 0 = CAPIMPL5) */
    uint32_t fs_ps_img;                   /* CAPIMPL5: agx_pipe_in.fs_ps_img (RW textures of the pixel program) */
    uint32_t fs_psuav;                    /* PSUAV (CAPIMPL P1): agx_pipe_in.fs_psuav (bit 0 side effects, bit 1 early-test frame, bit 2 late frame) */
    uint32_t fs_rt_cmask;                 /* MRT4U (CLIPMAT): FR2 colour mask word for unwritten bound targets, 0 = default */
    uint32_t fs_rt0_unwritten;            /* MSAADEC203 (MSWM0): target 0 bound but not written by the pixel program */
    uint32_t fs_ms_loop;                  /* MSLOOP4: agx_pipe_in.fs_ms_loop (the pass takes the words of g10_ms4_psatom) */
    uint32_t fs_depth_out;                /* CAPTURE-G-COMPILER 19: the pixel program writes depth (agx_pipe_in.fs_depth_out): PunchThrough, flag_26, conservative depth 0 (hardware fact) */
    uint32_t fs_discard;                  /* INTEGRATION 016.3: the pixel program has the discard frame (agx_pipe_in.fs_zero_word): pass type PunchThrough, flag_26 */
    uint32_t fs_blend_key, fs_blend_tile, fs_blend_const, fs_write_mask;   /* blending (agxumd_pipe.h agx_pipe_in): set by agx_pipe_apply; the generator reads them for the pass type, the colour mask and the D5 constants */
    uint64_t fs_smp_used;                  /* agxumd_pipe.h agx_pipe_in.fs_smp_used */
    uint32_t fs_tex_reg1, fs_smp_reg1;     /* agxumd_pipe.h agx_pipe_in (D.25) */
    uint32_t fs_gentex, fs_load_sampler;   /* agxumd_pipe.h agx_pipe_in: the general pixel texture path, the Load sampler element */
    uint32_t fs_const_slot, fs_const_words, fs_const_data[64];   /* agxumd_pipe.h agx_pipe_in: the pixel constant-data buffer (section 16) */
    uint32_t fs_blend_win;                 /* round 28: the blend constant is U4..U7 of the window record (textured / Load packs), D5 + 0xba0 is not written */
    uint32_t fs_uni_words;                 /* pixel window words the derived pixel ESL block loads (0 = the pack's block); the ETAB record of the table is written by the generator */
    uint32_t fs_xl;                         /* BINDLIM: the pixel block is the 32-word window one for the program's CBVs b2..b13 (the generator writes U4..U31 of the draw at fs_const + 0x10) */
    uint32_t fs_uni_ovr_n, fs_uni_ovr[28];  /* P9HANG.md round 4 (agx_pipe_in.fs_uni_ovr): words the generator writes for U4.. over the table (0 = none) */
    uint32_t fs_has_tex;                   /* D.24, set by agx_pipe_apply: 1 the pixel program samples a texture, 2 it does not (a draw of it needs no texture), 0 unknown (a pack's own program) */
    uint32_t tex_load;                     /* D.24: a Load-class template derived for the TEXTURED Load class (agx_gen1_add_pack_derived_cls class 9): the key says "texture":false, the pass treats it as textured */
    uint32_t depth_load;                   /* GENGAP (AGX_GG_GENGAP): the Load template registered for the depth + Load class (10, textured 11): the key says "depth":null, the pass has a depth target (the depth words are the generator's) */
    /* generator v2 + agxumd_props: the compiler properties of the pair's programs, set by agx_pipe_apply; when spill_valid the pool-request words of the user block ("uma3d", "uma_ta") are
     * DERIVED from them (agxumd_props.h) instead of read from the pack's property table */
    int spill_valid;
    struct agx_stage_in spill_vs, spill_fs;
} agx_progpack;

/* The image must stay valid (and unchanged) while the pack is used; it is not copied.  0, or -1 with the reason (which check, which item / site) in why. */
int agx_pp_open(agx_progpack *pp, const void *img, size_t len, char *why, size_t whycap);
void agx_pp_close(agx_progpack *pp);

/* by local name ("pipeline0.vs_esl") / by store name (first item with it); -1 when absent */
int agx_pp_find_local(const agx_progpack *pp, const char *local);
int agx_pp_find_name(const agx_progpack *pp, const char *name);
const agx_pp_role *agx_pp_role_find(const agx_progpack *pp, const char *role);
/* the program-property value of (group, field), 0 and *value, or -1 */
int agx_pp_prop_get(const agx_progpack *pp, const char *group, const char *field, uint64_t *value);

/* Does the key text of the pack contain `"vs_record":"<h>"` and `"fs_record":"<h>"` for these two 16-digit hashes (the canonical JSON of BLOBPACK.md)? */
int agx_pp_key_has_records(const agx_progpack *pp, const char *vs_hash16, const char *fs_hash16);

/* what placement needs from the layout */
typedef struct agx_pp_resolver {
    void *user;
    /* base VA of a role of the pack's vocabulary (USC, ETAB, CONST, VA0, HEAP_<sha8>, ESLV, ESLF, ATT, DESC, ...); 0 or -1 */
    int (*role_va)(void *user, const char *role, uint64_t *va);
    /* VA of the placed record item with this store name; 0 or -1 */
    int (*record_va)(void *user, const char *store_name, uint64_t *va);
    /* the layout's target offset of a PARAMETER site; 0 and *target, or -1 = take the pack's own target offset */
    int (*param_target)(void *user, const agx_pp_item *it, const agx_pp_site *s, uint32_t *target);
    /* optional: the complete VA of a site (record references whose rule needs the site's own target, build.py _site_sym); 0 and *va = used as it is, -1 = the rules above apply */
    int (*site_va)(void *user, const agx_pp_item *it, const agx_pp_site *s, uint64_t *va);
} agx_pp_resolver;

/* Copies item `idx` (its payload, holes untouched) into out[0, length) and re-encodes every relocation site for the resolver's VAs.  0, or -1 with the reason in why (a
 * missing role / record, a target the form cannot encode: sh4 needs 16 byte alignment and < 2^44, shdr 64 byte and < 2^48, jmp even and < 2^48). */
/* PERF.md section 8: the encoder agx_pp_place uses for one site (form AGX_PP_FORM_*): 0, or 1 / 2 / 3 = the VA does not fit an sh4 / shdr / jmp site */
int agx_pp_site_encode(uint32_t form, uint8_t *p, uint64_t va);
int agx_pp_place(const agx_progpack *pp, uint32_t idx, const agx_pp_resolver *r, uint8_t *out, size_t cap, char *why, size_t whycap);

/* the holes of an item: first / count in pp->holes (already range-checked) */
static inline const agx_pp_hole *agx_pp_item_holes(const agx_progpack *pp, const agx_pp_item *it, uint32_t *n) { *n = it->n_holes; return pp->holes + it->first_hole; }

uint32_t agx_pp_crc32(const void *p, size_t n);   /* zlib CRC-32 */

#ifdef __cplusplus
}
#endif
#endif /* AGXUMD_PROGPACK_H */
