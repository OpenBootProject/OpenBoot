// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Render replay (gate 10, replay mode): load the user-side objects of one macOS pass (the 0x9d0-byte user block, the VDM control stream, state blocks,
 * ESL end-of-tile / background programs, attachment and render-target descriptors, driver tables, ...) from a small data file, put them at GPU VAs of our
 * layout, relocate every address inside them, and point the render knobs at them. The data file is GENERATED on the host from a macOS 27.3 capture by
 * openboot-windows-drivers/tools/agxcap/gen_replay.py (a development stream) and holds Apple user-driver bytes for replay on the same machine: it lives outside
 * win/ and is never committed here. This module only reads it (pure code, no hardware, no allocation).
 *
 * Container (little endian; gen_replay.py is the writer, the layout comment there is the same text):
 *   0x00 "AGXRPL01"  0x08 u32 version = 1  0x0c u32 flags  0x10 u32 nseg  0x14 u32 nrel  0x18 u32 rec_off  0x1c u32 rec_len  0x20 u32 seg_off
 *   0x24 u32 rel_off  0x28 u32 total_len  0x2c..0x3f reserved
 *   seg (32 bytes): u64 gpu; u32 size (mapped bytes); u32 data_off (file offset, 0 = zero fill); u32 data_len; u32 data_start (offset of the data inside the segment);
 *                   u32 kind (0 data, 1 zero fill, 2 render target, 3 code heap, 4 gap = zero page of a target the capture has no mapping for); u32 call
 *   rel (24 bytes): u32 seg (0xffffffff = the user block); u32 off (inside the segment / block); u32 kind (0 q64, 1 esl, 2 u32, 3 sh4, 4 vdm6, 5 shdr, 6 jmp); u32 pad; u64 target (captured VA)
 * Relocation: new = dst[segment containing target] + (target - segment.gpu); q64 keeps the bits around the address (new = old - target + new_target), esl re-encodes the
 * two LoadImmediate32 halves (op and b2 kept), u32 must stay below 2^32. A site whose target is outside every segment is counted and left alone. */
#ifndef AGX_RENDER_REPLAY_H
#define AGX_RENDER_REPLAY_H

#include <stddef.h>
#include <stdint.h>
#include "agx_render.h"

#define AGX_RPL_HDR 0x40u
#define AGX_RPL_SEG_BYTES 32u
#define AGX_RPL_REL_BYTES 24u
#define AGX_RPL_REC_SEG 0xffffffffu

enum { AGX_RPL_SEG_DATA = 0, AGX_RPL_SEG_ZERO = 1, AGX_RPL_SEG_RT = 2, AGX_RPL_SEG_HEAP = 3, AGX_RPL_SEG_GAP = 4 };
/* SH4 (clear-nothing-report.md): a u64 whose bits 39:0 hold VA >> 4, the other bits kept (attachment descriptor +0x28 / +0x30: the render target's storage and tag
 * plane); VDM6: the program address of a 0x4000002e control-stream command, VA >> 6 split as byte 0 of the word at the site (bits 39:32) and the next word (bits 31:0) */
/* SHDR (render-recipe-report.md): the VA of a shader-load instruction in an ESL program (the fast-clear kernels, the end-of-tile shader, the triangle's vertex and
 * fragment shaders in the USC heap 0x10000000000 of the capture); VDM6 is an offset from 2^40, see agx_rpl_vdm6_get */
enum { AGX_RPL_REL_Q64 = 0, AGX_RPL_REL_ESL = 1, AGX_RPL_REL_U32 = 2, AGX_RPL_REL_SH4 = 3, AGX_RPL_REL_VDM6 = 4, AGX_RPL_REL_SHDR = 5, AGX_RPL_REL_JMP = 6 };
#define AGX_RPL_SH4_MASK 0xffffffffffull

struct agx_rpl {
    const uint8_t *img;
    uint32_t len, nseg, nrel, rec_off, rec_len, seg_off, rel_off;
};
#define AGX_RPL_PIN_LOW 0x10000ull /* segments captured below this VA keep their VA when rebased (the VDM state table at VA 0) */
struct agx_rpl_seg {
    uint64_t gpu;
    uint32_t size, data_off, data_len, data_start, kind, call;
};
struct agx_rpl_rel {
    uint32_t seg, off, kind;
    uint64_t target;
};
struct agx_rpl_stats {
    uint32_t copied;     /* segments with data copied */
    uint32_t zeroed;     /* bytes zero-filled */
    uint32_t relocs;     /* sites relocated */
    uint32_t unresolved; /* sites whose target is in no segment (left alone) */
    uint32_t bad;        /* sites refused (the bytes at the site do not decode to the recorded target, or a u32 overflowed) */
    uint32_t zero;       /* sites whose bytes are all zero (cut by the caller, e.g. the CLR_STREAM bisect forms): left zero */
    uint32_t bad_first;  /* index of the first refused site (valid when bad != 0) */
};

/* validate header, bounds and counts; every later accessor relies on it. AGX_EINVAL on any inconsistency. */
agx_status agx_rpl_open(struct agx_rpl *r, const void *img, size_t len);
void agx_rpl_seg_get(const struct agx_rpl *r, unsigned i, struct agx_rpl_seg *s);
void agx_rpl_rel_get(const struct agx_rpl *r, unsigned i, struct agx_rpl_rel *x);
const uint8_t *agx_rpl_rec(const struct agx_rpl *r); /* the captured user block (rec_len bytes) */

/* Merge a piece container (rec_len 0: more segments + their sites, e.g. the USC heap or the pipeline heap of a triangle) into the container in dst (*len bytes, cap bytes of room),
 * in place: the piece's data, then new segment and relocation tables (the old ones stay as dead bytes), header patched. AGX_EINVAL when either is invalid, the piece has a user block,
 * a segment overlaps one already there, or the result does not fit. Sites of dst that point into the piece resolve by VA once merged. */
agx_status agx_rpl_append(uint8_t *dst, size_t cap, size_t *len, const void *piece, size_t plen);

/* Destination VAs. Low-heap segments (captured VA below 4 GiB) are packed from base_lo, the others from base_hi, in 64 KiB steps; a base of 0 keeps the captured
 * VA of that class (identity: no relocation needed, the sites still apply as a no-op). off[i] = offset of segment i in a staging buffer of *total bytes
 * (segments back to back, 4 KiB aligned, mapped size). base_lo + low-heap total must stay below 4 GiB or AGX_EINVAL. */
agx_status agx_rpl_plan(const struct agx_rpl *r, uint64_t base_lo, uint64_t base_hi, uint64_t *dst, uint32_t *off, uint32_t *total);

/* The arena plan of mode 1 (agx_render.h AGX_RPL_ARENA_*): dst[i] = the captured VA, off[i] = the arena offset of that VA, *total = AGX_RPL_ARENA_BYTES.
 * AGX_EINVAL when a segment does not lie inside one window (the caller then stages the container in its own buffer with agx_rpl_plan).
 * agx_rpl_arena_off: the arena offset of [va, va + size), -1 when it is not inside one window; agx_rpl_arena_va: the VA of an arena offset (off < AGX_RPL_ARENA_BYTES). */
int64_t agx_rpl_arena_off(uint64_t va, uint32_t size);
uint64_t agx_rpl_arena_va(uint32_t off);
agx_status agx_rpl_plan_arena(const struct agx_rpl *r, uint64_t *dst, uint32_t *off, uint32_t *total);

/* Build the staged image: copy data, zero the rest, relocate every site against dst; the relocated user block goes to rec_out (rec_len bytes). stage has `total` bytes
 * from agx_rpl_plan. */
agx_status agx_rpl_apply(const struct agx_rpl *r, const uint64_t *dst, const uint32_t *off, uint8_t *stage, uint8_t *rec_out, struct agx_rpl_stats *st);

/* Set every knob that is a word of the (relocated) user block: user[n] words, the 3D common record words (rec + 0x2d0 + x), X_4F0..X_508, render target
 * size and tile from rec + 0x498 / 0x890. Returns the number of knobs set. */
unsigned agx_rpl_knobs(const uint8_t *rec, size_t rec_len, struct agx_rnd_cfg *c);
/* keep != 0 (RPL_KEEP): a knob already set in c (by hand) is left alone; agx_rpl_knobs = keep 0 */
unsigned agx_rpl_knobs_keep(const uint8_t *rec, size_t rec_len, struct agx_rnd_cfg *c, unsigned keep);

/* UMA: Apple's per-job MAX_COUNT of AGX_CR_UMA_PTC_PAGE_RESERVE_{CDM,GTP,FRG} (regs 0xa598 / 0xa5a0 / 0xa5a8, bits 47:32): clamp(request word 2 / 3, 0x60, 0x200), n = 3 for the
 * TA / 3D pool they share (halUpdatePTCMaxCount kext). agx_rnd_ptc_reg packs MAX_COUNT | RELOAD 0x40 | MIN 0x20 (0 = the reset value 0x60). */
uint32_t agx_rpl_ptc_max(uint32_t word2);
uint64_t agx_rnd_ptc_reg(uint64_t max_count);

/* The 3D record's "mirror" words (record +0x768.., +0x1d20..: a permuted copy of the user's 3D common record, kext copy3DCommonPassthroughData kext +
 * the record builder kext); 41 of the ~80 passed-through words (the others come from kernel fields). rec3d = the 0x2240-byte 3D record. */
void agx_rpl_mirror(const uint8_t *rec, size_t rec_len, uint8_t *rec3d);

/* ESL absolute-VA pair helpers (exported for the tests): decode / encode the two 8-byte LoadImmediate32 of a pair at p (16 bytes) */
uint64_t agx_esl_pair_get(const uint8_t *p);
uint64_t agx_rpl_vdm6_get(const uint8_t *p);
void agx_rpl_vdm6_set(uint8_t *p, uint64_t va);
uint64_t agx_rpl_shdr_get(const uint8_t *p);
void agx_rpl_shdr_set(uint8_t *p, uint64_t va);
uint64_t agx_rpl_jmp_get(const uint8_t *p);
void agx_rpl_jmp_set(uint8_t *p, uint64_t va);
void agx_esl_pair_set(uint8_t *p, uint64_t va);

#endif
