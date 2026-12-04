// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* NIR -> back-end IR for the stage-1 straight-line subset (design D3 / D4).
 *
 * Input: the entry point of a shader after agx3c_run_pipeline (scalar ALU, 32-bit bools, one
 * block). Every construct that the selection table does not mark hardware-proven is rejected
 * with "unsupported: ..." instead of being guessed.
 *
 * Values: each NIR scalar def has a value descriptor: a virtual register, a constant (kept as an
 * immediate until a consumer needs it in a register: then ldimm right before that consumer), or
 * a special-register read (thread id). Special-register values are NOT shared between ALU
 * consumers: each ALU consumer gets a fresh rld right before it (hardware fact / E3: the shape of
 * the hardware-passed kernels g5_sr_tid_x and cf_isel_tid). Only memory index operands use one
 * shared rld at the start of the kernel (kernel `copy`).
 */
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include "util/hash_table.h"
#include <string.h>
#include "nir.h"
#include "nir_builder.h"
#include "util/list.h"
#include "util/half_float.h"
#include "agx3_ir.h"
#include "agx3_binding.h"

enum { VK_NONE, VK_REG, VK_CONST, VK_SR, VK_ARG, VK_FF, VK_FFSEL, VK_UNDEF, VK_FCMP, VK_DP };   /* VK_DP (gaps): a preloaded uniform word of the draw (first vertex, base instance), absolute number v (agx3_binding.h) */   /* VK_ARG (S6): kernel argument word v (load_push_constant at byte 4 * v) */

struct val {
   uint8_t k;
   bool b;      /* a boolean produced by a hardware compare: 0 or 1 (NIR's true is ~0u) */
   uint8_t tup;   /* S5: the value is component `comp` of the register tuple (vector load) `v` */
   uint8_t comp;
   uint8_t sub;   /* S5: 8 / 16 = a sub-word value: only the low `sub` bits of the register mean anything (a load into the low half, a truncation) */
   uint8_t zx;    /* S5: the register is the value zero-extended to 32 bits (a sub-word load into a register that was zeroed first) */
   uint8_t neg;   /* fix pass 1: the boolean is the NEGATION of the 0/1 in the register (compare emitted with the result immediates #1, #0; only for values whose every use flips its sense itself) */
   uint32_t v;  /* vreg / constant / sr */
};

#define TCOPY_N 64
struct ctx {
   struct agx3_func *f;
   const void *cur_blk;                                                 /* section 14: the NIR block being selected (the tuple copy cache is per block) */
   struct { const void *blk; unsigned v, comp, r; } tcopy[TCOPY_N];
   struct { const void *blk; unsigned r; } srcache[SR_COUNT];             /* section 14: per-block special-register reads */
   nir_function_impl *impl;
   struct val *vals;
   uint8_t *skip;       /* 1 = address pattern node folded into the access, 2 = fused imul, 3 = folded fneg */
   unsigned *nuses, *struct_uses, *fold_uses;
   uint8_t *use_shift;  /* S5: shift + 1 of the memory access whose address chain a node belongs to (0 = none) */
   unsigned nuses_n;
   unsigned idx_vreg[SR_COUNT]; /* shared entry rld for memory indices, ~0 = none */
   unsigned entry[SR_COUNT * 2], nentry;  /* instruction positions of the entry rlds */
   char *err;
   size_t errsz;
   bool failed;
   uint8_t *phi_done;          /* S2: phi defs whose value is already decided by an if / loop */
   unsigned nlabel;
   nir_loop *cur_loop;
   bool in_break_arm;         /* emitting the (pure) instructions of a break arm: its final `break` is the jump to ignore */
   /* section 18 (AGX3C_NEST_APPLE): the exit phis of the innermost loop; every break of that loop first copies its source into xdst (all active lanes: the ones that stay overwrite it at
    * their own break) after a VUSE that keeps xdst live through the whole loop (the lanes that left keep their value in the register while the others run on) */
   nir_phi_instr **xphi;
   unsigned *xdst, nx;
   unsigned depth;            /* S5: flagged scopes open at the point being emitted */
   bool used_barrier;
   /* s1a fragment stage (docs/FRAGMENT.md) */
   bool frag;
   unsigned nslots, slot_loc[32], slot_comp[32], slot_vreg[32];   /* interpolation slots: slot k+1 */
   unsigned slot_unread[32];             /* P9HANG.md round 12 (agx3_opts.nocompact): a declared component the program does not read: it has a slot and a cf register, no interpolation */
   unsigned slot_mode[32], slot_cf[32];  /* 0 smooth, 1 flat (load_input), 2 noperspective, 3 smooth centroid (numbered with the smooth ones, exported as 0); cf register the pixel program reads the slot from (VARYINGS.md 2.3: W = cf0 if any smooth, then smooth, flat, noperspective) */
   struct { bool set; struct val v; } fout[8][4];                 /* colour components written to render target t (section 19: up to eight rgba8-class targets) */
   bool fdepth_set; struct val fdepth;   /* section 19: the SV_Depth value (store_output FRAG_RESULT_DEPTH) */
   unsigned discard_rel_blk, discard_rel_ins;   /* section 19: the discard frame's pixrel (a program without outputs ends it with #0x201) */
   unsigned ftmask;           /* s2: bit t = a component of render target t is written */
   unsigned fout_n;
   float ucons[16];           /* --frag-consts=uniform: distinct non-code constants, ascending */
   unsigned nucons;
   unsigned ucode[8], nucode;
   unsigned nlstcol;
   /* blending (BLEND.md): the pipeline key's blend state is on; blend_P = the vreg of the lldcol result (the tile colour, rgba8 packed) */
   bool blend_on;          /* the blend arithmetic is applied to the colour components */
   bool blend_const;       /* the equation reads the blend constant (U4..U6 / U3: the fragment ESL block must load it) */
   bool blend_tile;        /* ... and some destination channel is read: the program starts with the tile load (otherwise the equation needs no destination and there is no lldcol) */
   unsigned blend_P;
   /* GG3B (mrt_blend): the blend state per render target: the tile colour of target t (vreg / pair), whether this target's tile is read, the pixwait bits already waited at the loads */
   struct { bool tile; unsigned P; } mb[8];
   unsigned mb_waited;
   bool blend_head;        /* the tile load and both pixwaits sit at the start of the program (no texture: the r_bl_* shape); with a texture the load follows the sample (oracle dwm-like programs) */
   /* s2a: float compares of a fragment program fused into the select that uses them (op10605 cc 3 / 7, docs/FRAGMENT.md) */
   struct { unsigned a, b, cc; } fcmp[256];
   unsigned nfcmp;
   /* s2a texture (docs/FRAGMENT.md): the captured staging + sample block is a template; the sample result is the pinned R0..R3 */
   bool tex_on;
   bool reads_w;                          /* FRAGW: the program reads gl_FragCoord.w next to varyings: W = cf0 and the varyings start at cf1 */
   unsigned slot_base;                    /* gaps item 3: interpolation slots taken by the texture template (the coordinate varying: slots 1, 2) */
   unsigned tex_loc, tex_v[4], tex_kind;
   unsigned tex_reg1, smp_reg1;   /* D.25: the template's t / s register + 1 (0 = not known: not a plain variable) */
   /* s2a vertex stage (docs/VERTEX.md) */
   bool vert;
   bool vtex;                               /* CAPIMPL2: a vertex program that samples (agx3_vert_samples): textures through the compute forms, U0/8 states, U2/8 samplers, every preloaded word 4 up */
   /* E1 compute textures (agx3_binding.h AGX3_CS_*): descriptor pairs, their uniform numbers, the buffer-slot shift, the staging-window rotation */
   unsigned cs_pairs, u_tex, u_img, u_smp, slot0, ucoord_next, load_smp;
   unsigned gg_scr;                       /* GG2B: scratch uniform words handed out to the half operands / pack sources of the new texture forms */
   unsigned loop_level;       /* loops open at the point being emitted */
   unsigned cur_loop_n;       /* nest number of the innermost open loop (its body is emitted at that depth) */
   bool cs_imgstore;
   bool ps_img;               /* CAPIMPL5: a pixel program with RW textures (agx3_binding.h AGX3_PS_IMG_*: U2/8 read states, U4/8 write states, U6/8 samplers, CBVs from U8/8) */
   bool cs_texread;           /* the kernel reads a texture (Load / Sample / RW read): image-store windows start above the coordinate windows U0..U3 */
   unsigned nimgst;           /* image stores emitted (window rotation) */
   bool uavdisc;              /* UAVDISC: the pixel UAV program's mid-program discard frame (frag_discard_uav) was emitted */
   bool ps_reads_cbv;                       /* section 19: the pixel program reads a constant buffer (its pointers sit in U4/8, U6/8) */
   unsigned ps_ntex, tex8;                  /* P9HANG.md round 2: texture instructions of a general-path pixel program, the AGX3_TEX8_* bits in force for it */
   unsigned ms_cv;                          /* MSCOLOR: the vreg (low half) holding SR_CVGINFO of a multisample pixel program (valid when ms_cv_set) */
   bool ms_cv_set;
   bool smask_frame;        /* MSRAST: frag_smask_frame emitted the sample-mask frame (the pipeline's pass type and pixel ESL follow Apple's [[sample_mask]] program) */
   bool ms_discard;         /* MSCOLOR2: the multisample discard frames were emitted (the coverage read for the colour follows them) */
   /* MSLOOP4: Apple's 4x per-sample loop frame (oracle atom_s4 / scol_s4): the pixel program runs once per covered SAMPLE inside the loop (a program with SV_SampleIndex), or its pixel-frequency body once before it */
   bool msl;                /* the program is compiled with the loop frame (frag_msl_wanted) */
   bool msl_dep;            /* it reads the sample index: the frame opens in front of the body, else in front of the colour / depth frames */
   bool msl_open;
   bool msl_depth;          /* the late depth frame (a pixel UAV program without [earlydepthstencil]) sits inside the loop */
   unsigned msl_bit, msl_cnt, msl_m, msl_zc, msl_lab_top, msl_lab_skip;
   bool ps_gentex, ps_pixwait;              /* pixel: textures through the E1 path (no fs_tex template); the pixwait #1 #0x200 in front of the first texture instruction is out */
   unsigned vin_v[32];                     /* vreg of agx3_vabi.in[k] (pinned to its register), ~0 = the shader does not read it */
   struct { bool set; struct val v; } vout[48];
};
AGX3_TLS struct agx3_vabi agx3_vabi;
AGX3_TLS struct agx3_vinfo agx3_vinfo;

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

static void unsup(struct ctx *c, const char *fmt, ...)
{
   va_list ap;
   if (c->failed)
      return;
   c->failed = true;
   int n = snprintf(c->err, c->errsz, "unsupported: ");
   va_start(ap, fmt);
   vsnprintf(c->err + n, c->errsz - n, fmt, ap);
   va_end(ap);
}

static struct agx3_instr *emit_ops(struct ctx *c, unsigned id, const struct agx3_op *ops, unsigned n)
{
   struct agx3_instr *i = agx3_emit(c->f, 0, id, n, ops);
   const struct agx3_opinfo *oi = agx3_opinfo(id);
   i->ops[agx3_flags_index(i)].imm |= oi->base_flags;
   return i;
}
#define EMIT(c, id, ...)                                                       \
   do {                                                                        \
      struct agx3_op _o[] = {__VA_ARGS__};                                     \
      emit_ops(c, id, _o, ARRAY_LEN(_o));                                      \
   } while (0)

/* S6: an argument word is the uniform U<2 * first_raw_slot + j>; first_raw_slot is only known when every buffer access has been emitted, so the operand carries the word
 * index j and the marker off = 1 until agx3_fix_args (below) adds the base */
static struct agx3_op arg_uniform(unsigned j)
{
   return (struct agx3_op){.kind = OPK_UNI, .v = j, .off = 1, .imm = 4};
}

/* an absolute preloaded uniform word (no relocation: off = 0 and a 4-byte window; not a buffer pair, the 'B' pattern is never used with it) */
static struct agx3_op dp_uniform(unsigned n)
{
   return (struct agx3_op){.kind = OPK_UNI, .v = n, .off = 0, .imm = 4};
}

static unsigned mat_const(struct ctx *c, uint32_t k)
{
   unsigned v = agx3_new_vreg(c->f);
   if (k == 0)
      EMIT(c, 574, OP_D(v), OP_I(0));
   else
      EMIT(c, 12715, OP_D(v), OP_I(0), OP_I(k));
   return v;
}

/* the special-register read of one value: op14980 into a whole register; the 16-bit registers (local id, group size, linear id) are read
 * into the low half by op14981 and the high half is zeroed by op575 (kernels g5_sr_local_x, g5_sr_tgsz_x, g5_sr_lin_id, g3_tg_rev_i) */
static void emit_rld(struct ctx *c, unsigned v, unsigned sr)
{
   if (agx3_sr_is16(sr)) {
      EMIT(c, 14981, OP_DL(v), OP_I(0), OP_SR(sr), OP_I(0));
      EMIT(c, 575, OP_DH(v), OP_I(0));
   } else
      EMIT(c, 14980, OP_D(v), OP_I(0), OP_SR(sr), OP_I(0));
}

static unsigned fresh_rld(struct ctx *c, unsigned sr)
{
   unsigned v = agx3_new_vreg(c->f);
   emit_rld(c, v, sr);
   return v;
}

/* registers for ALU sources: constants are materialised first, special-register reads last (so
 * the fresh rld is the instruction right before its consumer) */
static void gather(struct ctx *c, const struct val *in, unsigned n, unsigned *out)
{
   for (unsigned k = 0; k < n; k++) {
      if (in[k].k == VK_REG && in[k].tup) {            /* a component of a vector load: copy it out (op11079 +0, the move of g3_ld128) */
         unsigned h = (in[k].v * 4u + in[k].comp) % TCOPY_N;      /* section 14: once per NIR block (the first use's copy dominates the later uses of the block) */
         if (!agx3_opts.no_tcopy_cache && c->tcopy[h].blk == c->cur_blk && c->tcopy[h].blk && c->tcopy[h].v == in[k].v && c->tcopy[h].comp == in[k].comp) {
            out[k] = c->tcopy[h].r;
            continue;
         }
         out[k] = agx3_new_vreg(c->f);
         EMIT(c, 11079, OP_D(out[k]), OP_I(0), OP_I(0), OP_SO(in[k].v, in[k].comp), OP_I(0));
         c->tcopy[h].blk = c->cur_blk; c->tcopy[h].v = in[k].v; c->tcopy[h].comp = in[k].comp; c->tcopy[h].r = out[k];
      } else if (in[k].k == VK_ARG) {             /* S6: the uniform -> register move of Apple's code (op606), fresh at each consumer */
         out[k] = agx3_new_vreg(c->f);
         EMIT(c, 606, OP_D(out[k]), OP_I(0), arg_uniform(in[k].v), OP_I(0));
      } else if (in[k].k == VK_DP) {                /* gaps: preloaded draw word -> register (op606, the uniform -> register move of Apple's code) */
         out[k] = agx3_new_vreg(c->f);
         EMIT(c, 606, OP_D(out[k]), OP_I(0), dp_uniform(in[k].v), OP_I(0));
      } else if (in[k].k == VK_REG)
         out[k] = in[k].v;
      else if (in[k].k == VK_CONST)
         out[k] = mat_const(c, in[k].v);
      else if (in[k].k == VK_FF || in[k].k == VK_FFSEL || in[k].k == VK_UNDEF || in[k].k == VK_FCMP) {      /* s1a: markers, not registers */
         unsup(c, "a front-facing / undefined value is used where a register is needed (only `gl_FrontFacing ? const : const` as a colour component has a capture)");
         out[k] = 0;
      }
   }
   for (unsigned k = 0; k < n; k++) {
      if (in[k].k != VK_SR)
         continue;
      out[k] = ~0u;
      for (unsigned j = 0; j < k; j++)
         if (in[j].k == VK_SR && in[j].v == in[k].v)
            out[k] = out[j];
      bool stable = in[k].v <= SR_LIN_ID || in[k].v == SR_VERTEXID || in[k].v == SR_INSTID;   /* section 14: ids that do not change during the thread: read once per NIR block */
      if (out[k] == ~0u && stable && !agx3_opts.no_tcopy_cache && c->srcache[in[k].v].blk && c->srcache[in[k].v].blk == c->cur_blk)
         out[k] = c->srcache[in[k].v].r;
      if (out[k] == ~0u) {
         out[k] = fresh_rld(c, in[k].v);
         if (stable) {
            c->srcache[in[k].v].blk = c->cur_blk;
            c->srcache[in[k].v].r = out[k];
         }
      }
   }
}

static struct val *valp(struct ctx *c, const nir_def *d, unsigned comp)
{
   return &c->vals[d->index * 4 + comp];
}

static struct val srcval(struct ctx *c, nir_alu_instr *alu, unsigned i)
{
   struct val v = *valp(c, alu->src[i].src.ssa, alu->src[i].swizzle[0]);
   if (v.k == VK_UNDEF)
      unsup(c, "an undefined value is used (a colour component or a variable that the shader never wrote)");
   else if (v.k == VK_NONE)
      unsup(c, "internal: operand %u of %s has no value", i, nir_op_infos[alu->op].name);
   return v;
}

/* ---- address patterns: off = (leaf << shift) + imm; shift = log2 of the access element (design 4.1 step 5; ISA reference 4: the index register counts ELEMENTS of the access size) ---- */
struct amatch {
   nir_scalar leaf;
   bool has_leaf;
   uint32_t imm;
   nir_def *nodes[4];
   unsigned nn;
   unsigned shift;
   bool allow_lsh;      /* set by addr_operands only: the other matchers keep the exact-shift rule */
   unsigned lsh;        /* section 15: the leaf is shifted left by more than the element: index = leaf << lsh (one op15311; the table loads of the constant-data buffer, x * 16 + 4j) */
};

static bool match_addr(nir_scalar s, struct amatch *m)
{
   s = nir_scalar_chase_movs(s);
   uint32_t unit = 1u << m->shift;
   if (nir_scalar_is_const(s)) {
      uint32_t k = nir_scalar_as_uint(s);
      if (k % unit || k > 0xffff)
         return false;
      m->imm += k;
      return true;
   }
   if (!nir_scalar_is_alu(s) || m->nn >= 4) {
      if (m->shift == 0) {          /* a byte access: any register is the index */
         m->leaf = s;
         m->has_leaf = true;
         return true;
      }
      return false;
   }
   nir_op op = nir_scalar_alu_op(s);
   unsigned nin = nir_op_infos[op].num_inputs;      /* unary ops have no second source (a byte-access leaf can be any ALU result) */
   /* an op with a sized (vector) source (pack_half_2x16, vecN, fdotN ...) cannot be chased to a scalar source (nir_scalar_chase_alu_src asserts); it is a leaf, never an address node */
   for (unsigned q = 0; q < nin; q++)
      if (nir_op_infos[op].input_sizes[q] > 1)
         nin = 0;
   if (nin != 2) {
      if (m->shift == 0) {
         m->leaf = s;
         m->has_leaf = true;
         return true;
      }
      return false;
   }
   nir_scalar a = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 0));
   nir_scalar b = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 1));
   if (m->shift > 0 && op == nir_op_ishl && nir_scalar_is_const(b) && nir_scalar_as_uint(b) == m->shift) {
      m->nodes[m->nn++] = s.def;
      m->leaf = a;
      m->has_leaf = true;
      return true;
   }
   if (m->shift > 0 && op == nir_op_ishl && nir_scalar_is_const(b) && nir_scalar_as_uint(b) > m->shift && nir_scalar_as_uint(b) < 32 && m->allow_lsh && !m->lsh && !getenv("AGX3C_NO_LSH")) {
      m->nodes[m->nn++] = s.def;
      m->leaf = a;
      m->has_leaf = true;
      m->lsh = nir_scalar_as_uint(b) - m->shift;
      return true;
   }
   if (m->shift > 0 && op == nir_op_imul && (nir_scalar_is_const(a) || nir_scalar_is_const(b))) {
      nir_scalar k = nir_scalar_is_const(b) ? b : a, x = nir_scalar_is_const(b) ? a : b;
      if (nir_scalar_as_uint(k) != unit)
         return false;
      m->nodes[m->nn++] = s.def;
      m->leaf = x;
      m->has_leaf = true;
      return true;
   }
   if (op == nir_op_iadd) {
      bool bc = nir_scalar_is_const(b), ac = nir_scalar_is_const(a);
      if (bc == ac) {
         if (m->shift == 0) {
            m->leaf = s;
            m->has_leaf = true;
            return true;
         }
         return false;
      }
      uint32_t k = nir_scalar_as_uint(bc ? b : a);
      if (k % unit || k > 0xffff)
         return false;
      m->nodes[m->nn++] = s.def;
      m->imm += k;
      return match_addr(bc ? a : b, m);
   }
   if (m->shift == 0) {
      m->leaf = s;
      m->has_leaf = true;
      return true;
   }
   return false;
}

static bool is_node_op(nir_alu_instr *alu)
{
   return alu->def.bit_size == 32 && alu->def.num_components == 1 &&
          (alu->op == nir_op_ishl || alu->op == nir_op_imul || alu->op == nir_op_iadd);
}

/* the memory intrinsics: the index of the byte-offset source and log2 of the index element (vec2 = 8 bytes, vec4 = 16; a vec3 is split into scalars) */
static bool acc_info(nir_intrinsic_instr *in, unsigned *shift, unsigned *offi)
{
   unsigned bits, n;
   switch (in->intrinsic) {
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_load_ubo:
      bits = in->def.bit_size, n = in->def.num_components, *offi = 1;
      break;
   case nir_intrinsic_store_ssbo:
      bits = in->src[0].ssa->bit_size, n = in->src[0].ssa->num_components, *offi = 2;
      break;
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:       /* GG5SPEC A.2 */
      bits = 32, n = 1, *offi = 1;
      break;
   case nir_intrinsic_load_shared:
      bits = in->def.bit_size, n = in->def.num_components, *offi = 0;
      break;
   case nir_intrinsic_shared_atomic:          /* section 14 */
   case nir_intrinsic_shared_atomic_swap:     /* GG5SPEC A.4 */
      bits = 32, n = 1, *offi = 0;
      break;
   case nir_intrinsic_store_shared:
      bits = in->src[0].ssa->bit_size, n = in->src[0].ssa->num_components, *offi = 1;
      break;
   default:
      return false;
   }
   unsigned e = bits / 8 * ((n == 2 || n == 4) ? n : 1);
   if (e != 1 && e != 2 && e != 4 && e != 8 && e != 16)
      return false;
   *shift = e == 1 ? 0 : e == 2 ? 1 : e == 4 ? 2 : e == 8 ? 3 : 4;
   return true;
}

static unsigned count_uses(nir_def *d)
{
   return list_length(&d->uses);
}

/* fadd(a, fneg(b)) -> src2 negate modifier. Returns the index of the fadd source that is a
 * foldable fneg (src1 preferred; a src0 fneg is swapped into src2), or -1 */
static int fneg_choice(nir_alu_instr *alu)
{
   if (alu->op != nir_op_fadd || alu->def.bit_size != 32 || alu->def.num_components != 1)
      return -1;
   for (int k = 1; k >= 0; k--) {
      nir_def *d = alu->src[k].src.ssa;
      if (nir_def_instr(d)->type == nir_instr_type_alu) {
         nir_alu_instr *n = nir_instr_as_alu(nir_def_instr(d));
         if (n->op == nir_op_fneg && n->def.bit_size == 32 && n->def.num_components == 1)
            return k;
      }
   }
   return -1;
}

/* analysis: which defs are folded into their users and need no instruction of their own */
static void analyse(struct ctx *c)
{
   unsigned n = c->impl->ssa_alloc;
   c->skip = calloc(n, 1);
   c->nuses = calloc(n, sizeof(unsigned));
   c->struct_uses = calloc(n, sizeof(unsigned));
   c->fold_uses = calloc(n, sizeof(unsigned));
   c->use_shift = calloc(n, 1);
   c->nuses_n = n;
   nir_foreach_block(block, c->impl) {
      nir_foreach_instr(instr, block) {
         nir_def *d = NULL;
         if (instr->type == nir_instr_type_alu)
            d = &nir_instr_as_alu(instr)->def;
         else if (instr->type == nir_instr_type_intrinsic && nir_intrinsic_infos[nir_instr_as_intrinsic(instr)->intrinsic].has_dest)
            d = &nir_instr_as_intrinsic(instr)->def;
         else if (instr->type == nir_instr_type_load_const)
            d = &nir_instr_as_load_const(instr)->def;
         if (d)
            c->nuses[d->index] = count_uses(d);
      }
   }
   /* fneg folded into the second operand of fadd */
   nir_foreach_block(block, c->impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         int fc = fneg_choice(alu);
         if (fc >= 0)
            c->fold_uses[alu->src[fc].src.ssa->index]++;
      }
   }
   /* address patterns, in reverse program order so that users are decided before their operands */
   nir_block *blk = nir_start_block(c->impl);
   (void)blk;
   unsigned ninstr = 0;
   nir_foreach_block(block, c->impl)
      nir_foreach_instr(instr, block) ninstr++;
   nir_instr **ins = malloc((ninstr + 1) * sizeof(*ins));
   unsigned k = 0;
   nir_foreach_block(block, c->impl)
      nir_foreach_instr(instr, block) ins[k++] = instr;
   for (int q = ninstr - 1; q >= 0; q--) {
      nir_instr *instr = ins[q];
      unsigned ash, aoff;
      if (instr->type == nir_instr_type_intrinsic && acc_info(nir_instr_as_intrinsic(instr), &ash, &aoff)) {
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         struct amatch m = {0};
         m.shift = ash;
         if (match_addr(nir_scalar_resolved(in->src[aoff].ssa, 0), &m) && m.nn) {
            c->struct_uses[m.nodes[0]->index]++;
            c->use_shift[m.nodes[0]->index] = ash + 1;
         }
      } else if (instr->type == nir_instr_type_alu && is_node_op(nir_instr_as_alu(instr))) {
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         struct amatch m = {0};
         m.shift = 2;           /* ALU nodes are folded only through a 32-bit access chain: the shift of the user decides */
         if (alu->def.index < c->nuses_n && c->use_shift[alu->def.index])
            m.shift = c->use_shift[alu->def.index] - 1;
         if (match_addr(nir_get_scalar(&alu->def, 0), &m) && m.nn && m.nodes[0] == &alu->def &&
             c->nuses[alu->def.index] && c->nuses[alu->def.index] == c->struct_uses[alu->def.index]) {
            c->skip[alu->def.index] = 1;
            if (m.nn > 1) {
               c->struct_uses[m.nodes[1]->index]++;
               c->use_shift[m.nodes[1]->index] = c->use_shift[alu->def.index];
            }
         }
      }
   }
   free(ins);
   /* imul + iadd -> imad: the imul has no other user */
   nir_foreach_block(block, c->impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         if (alu->op != nir_op_iadd || alu->def.bit_size != 32 || c->skip[alu->def.index])
            continue;
         for (unsigned s = 0; s < 2; s++) {
            nir_def *d = alu->src[s].src.ssa;
            if (nir_def_instr(d)->type == nir_instr_type_alu &&
                nir_instr_as_alu(nir_def_instr(d))->op == nir_op_imul && c->nuses[d->index] == 1 &&
                !c->skip[d->index]) {
               c->skip[d->index] = 2;
               break;
            }
         }
      }
   }
   nir_foreach_block(block, c->impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         if (alu->op == nir_op_fneg && c->nuses[alu->def.index] &&
             c->nuses[alu->def.index] == c->fold_uses[alu->def.index])
            c->skip[alu->def.index] = 3;
      }
   }
}

/* ---- memory ---- */
static unsigned index_for(struct ctx *c, unsigned sr)
{
   if (c->idx_vreg[sr] == ~0u) {
      unsigned v = agx3_new_vreg(c->f);
      c->idx_vreg[sr] = v;
      c->entry[c->nentry++] = c->f->blocks[0].n;
      emit_rld(c, v, sr);
      if (agx3_sr_is16(sr))
         c->entry[c->nentry++] = c->f->blocks[0].n - 1;
   }
   return c->idx_vreg[sr];
}

static void set_class(struct ctx *c, unsigned v, unsigned cls)
{
   struct agx3_func *f = c->f;
   if (v + 1 > f->vclass_n) {
      f->vclass = realloc(f->vclass, v + 1);
      memset(f->vclass + f->vclass_n, RC_R32, v + 1 - f->vclass_n);
      f->vclass_n = v + 1;
   }
   f->vclass[v] = cls;
}

static unsigned new_tuple(struct ctx *c, unsigned n)
{
   unsigned v = agx3_new_vreg(c->f);
   set_class(c, v, n == 2 ? RC_PAIR : RC_QUAD);
   return v;
}

/* index register and byte offset of one access. `shift` = log2 of the index element (the register counts elements of the access size).
 * Only 32-bit scalar device loads take an immediate byte offset (kernel g3_ld_imm shows 0x1c, 0x7c, 0xfc; no other access form has a hardware kernel
 * with a non-zero offset): `lim` is the largest immediate; anything above is added to the index in elements (`op11079` idx' = idx + c / size, or
 * `ldimm` + `op11082` above 255; ISA reference 4: `in[256+idx]`). `extra` = constant bytes added to the address (the components of a split vec3). */
static bool addr_operands(struct ctx *c, nir_intrinsic_instr *in, unsigned offi, unsigned shift, unsigned lim, uint32_t extra,
                          unsigned *idx, uint32_t *imm)
{
   struct amatch m = {0};
   m.shift = shift;
   m.imm = extra;
   m.allow_lsh = true;
   nir_scalar s = nir_scalar_resolved(in->src[offi].ssa, 0);
   if (match_addr(s, &m)) {
      uint32_t bytes = m.imm;
      struct val lv = {.k = VK_CONST};
      if (m.has_leaf)
         lv = *valp(c, m.leaf.def, m.leaf.comp);
      if (lv.k == VK_CONST) {                 /* constant address */
         bytes += m.has_leaf ? lv.v << (shift + m.lsh) : 0;
         if (bytes <= lim) {
            *idx = mat_const(c, 0);
            *imm = bytes;
         } else {
            *idx = mat_const(c, bytes >> shift);
            *imm = 0;
         }
         return true;
      }
      if (lv.k == VK_NONE) {
         unsup(c, "internal: address leaf has no value");
         return false;
      }
      uint32_t fold = 0;
      *imm = bytes;
      bool wrap = false;
      if (lim == AGX3_TG_IMM_MAX && bytes && m.has_leaf) {
         /* section 15: the threadgroup forms read the 16-bit low half of the index register: the offset folds only when the leaf itself is a 16-bit unsigned value (range analysis),
          * otherwise (x - 1 + 256 with x = 0) the 32-bit sum must be formed first, as before */
         struct hash_table *ht = _mesa_pointer_hash_table_create(NULL);
         wrap = nir_unsigned_upper_bound(c->impl->function->shader, ht, m.leaf) > 0xffffu >> m.lsh;
         _mesa_hash_table_destroy(ht, NULL);
      }
      if (bytes > lim || wrap) {
         *imm = 0;
         fold = bytes >> shift;
      }
      if (!fold && !m.lsh && !(lv.k == VK_REG && lv.tup) && lv.k != VK_ARG) {
         *idx = lv.k == VK_SR ? index_for(c, lv.v) : lv.v;
         return true;
      }
      unsigned base;
      gather(c, &lv, 1, &base);               /* a special-register leaf gets a fresh rld, a tuple component is extracted */
      if (m.lsh) {
         unsigned t = agx3_new_vreg(c->f);
         EMIT(c, 15311, OP_D(t), OP_I(0), OP_I(0), OP_S(base), OP_I(0), OP_I(m.lsh), OP_I(0x20));
         base = t;
      }
      if (!fold) {
         *idx = base;
         return true;
      }
      unsigned d = agx3_new_vreg(c->f);
      if (fold <= 255) {
         EMIT(c, 11079, OP_D(d), OP_I(0), OP_I(fold), OP_S(base), OP_I(0));
      } else {
         unsigned k = mat_const(c, fold);
         EMIT(c, 11082, OP_D(d), OP_I(0), OP_S(base), OP_I(0), OP_S(k), OP_I(0));
      }
      *idx = d;
      return true;
   }
   /* general offset: index = off >> shift (needs an access aligned to its element) */
   unsigned unit = 1u << shift;
   bool has_align = nir_intrinsic_infos[in->intrinsic].index_map[NIR_INTRINSIC_ALIGN_MUL] != 0;
   if (shift > 0 && has_align && (nir_intrinsic_align_mul(in) % unit || nir_intrinsic_align_offset(in) % unit)) {
      if (unit == 4)
         unsup(c, "ssbo access with align_mul < 4");
      else
         unsup(c, "memory access with an alignment below its %u-byte element (the index register counts elements)", unit);
      return false;
   }
   struct val ov = *valp(c, in->src[offi].ssa, 0);
   if (ov.k == VK_NONE) {
      unsup(c, "internal: address has no value");
      return false;
   }
   unsigned r;
   gather(c, &ov, 1, &r);
   if (extra) {                           /* a component of a split vec3: its constant byte offset is added before the shift */
      unsigned d1 = agx3_new_vreg(c->f);
      if (extra <= 255) {
         EMIT(c, 11079, OP_D(d1), OP_I(0), OP_I(extra), OP_S(r), OP_I(0));
      } else {
         unsigned kx = mat_const(c, extra);
         EMIT(c, 11082, OP_D(d1), OP_I(0), OP_S(r), OP_I(0), OP_S(kx), OP_I(0));
      }
      r = d1;
   }
   if (!shift) {
      *idx = r;
      *imm = 0;
      return true;
   }
   unsigned k2 = mat_const(c, shift), d = agx3_new_vreg(c->f);
   EMIT(c, 17166, OP_D(d), OP_I(0), OP_I(0), OP_S(r), OP_I(0), OP_S(k2), OP_I(0), OP_I(0x20));
   *idx = d;
   *imm = 0;
   return true;
}

static bool const_slot(struct ctx *c, nir_intrinsic_instr *in, unsigned *slot)
{
   unsigned si = in->intrinsic == nir_intrinsic_store_ssbo ? 1 : 0;
   if (!nir_src_is_const(in->src[si])) {
      unsup(c, "indirect buffer index");
      return false;
   }
   *slot = nir_src_as_uint(in->src[si]) + c->slot0;     /* E1: the descriptor pairs come first in the pointer table */
   if (c->vtex)
      *slot += 2;                                        /* CAPIMPL2: a vertex program that samples has its buffer pointers 4 words up (g4_vtex_vb C: the stage_in buffer at U4/8) */
   if (c->frag && *slot >= AGX3_PS_CBV_FIRST_SLOT && *slot < AGX3_PS_CBV_FIRST_SLOT + AGX3_BL_CBV_SLOTS)
      return true;                                       /* PSUAV: a pixel UAV is a pair of the 32-word pixel window (agx3c_frag.c psuav_lower) */
   if (*slot > 7) {
      unsup(c, "buffer slot %u (at most 8 pointer-table slots, %u of them descriptor pairs)", *slot, c->slot0);
      return false;
   }
   return true;
}

/* device access forms: bits / components -> (load id, store id, ctrl word, size operand), all from hardware-passed kernels of the table */
struct mform {
   unsigned ld, st, ctrl, size, tup;   /* tup: 0 scalar, 2 pair, 4 quad */
};

static bool mem_form(struct ctx *c, unsigned bits, unsigned n, struct mform *f)
{
   if (bits == 32 && n == 1)
      *f = (struct mform){13555, 17333, 0x20000812, 4, 0};
   else if (bits == 32 && n == 2)
      *f = (struct mform){13564, 17342, 0x20000832, 8, 2};          /* g3_ld64 */
   else if (bits == 32 && n == 4)
      *f = (struct mform){13582, 17360, 0x200008f2, 16, 4};         /* g3_ld128 */
   else if (bits == 8 && n == 1)
      *f = (struct mform){13519, 17297, 0x20000810, 1, 0};          /* g3_ld8_lo, g3_st8 */
   else if (bits == 16 && n == 1)
      *f = (struct mform){13519, 17297, 0x20000811, 2, 0};          /* g3_ld16_lo, g3_st16 */
   else {
      unsup(c, "device access of %u components of %u bits (hardware kernels show 32-bit scalar / vec2 / vec4 and 8 / 16-bit scalars; "
               "vec3 is split into scalars)", n, bits);
      return false;
   }
   return true;
}

/* index unit of a device access: the element size, or 4 bytes when the access is only 4-byte aligned (ByteAddressBuffer Load2 / Load4 at 4-byte offsets,
 * packed HLSL structs): Apple's code for these (oracle s12 a1) is the same vec2 / vec4 load / store with the index in words, size operand #0x4
 * (op13582 / op13564 / op17360 / op17342 ..., #0x4; rows capg_rows_mem.tsv) */
static unsigned mem_unit(nir_intrinsic_instr *in, unsigned offi, uint32_t extra, unsigned size, unsigned *sh)
{
   *sh = size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : size == 8 ? 3 : 4;
   if (size > 4 && nir_intrinsic_infos[in->intrinsic].index_map[NIR_INTRINSIC_ALIGN_MUL]) {
      unsigned a = nir_intrinsic_align(in);
      struct amatch m = {0};
      m.shift = *sh;
      m.imm = extra;
      /* an address that matches in elements keeps the element unit (the forms of the passing kernels stay as they were) */
      if (a < size && a % 4 == 0 && !match_addr(nir_scalar_resolved(in->src[offi].ssa, 0), &m)) {
         *sh = 2;
         return 4;
      }
   }
   return size;
}

static void load_one(struct ctx *c, nir_intrinsic_instr *in, unsigned slot, unsigned n, unsigned comp0, uint32_t extra)
{
   struct mform f;
   unsigned bits = in->def.bit_size;
   if (!mem_form(c, bits, n, &f))
      return;
   unsigned sh, idx;
   f.size = mem_unit(in, 1, extra, f.size, &sh);
   uint32_t imm;
   if (!addr_operands(c, in, 1, sh, (bits == 32 && n == 1) ? 0xfc : 0, extra, &idx, &imm))
      return;
   if (f.tup) {
      unsigned q = new_tuple(c, f.tup);
      EMIT(c, f.ld, OP_DT(q, f.tup), OP_I(0), OP_I(f.ctrl), OP_U(2 * slot, 8), OP_I(0), OP_S(idx), OP_I(0), OP_I(imm), OP_I(f.size));
      for (unsigned k = 0; k < n; k++)
         *valp(c, &in->def, comp0 + k) = (struct val){.k = VK_REG, .v = q, .tup = 1, .comp = k};
      return;
   }
   unsigned d = agx3_new_vreg(c->f);
   if (bits < 32) {
      /* the destination is zeroed first (kernels g3_ld8_lo / g3_ld16_lo preload the register with ldimm and show the load writing only the low half): the
       * value is then the zero-extended load in the whole register, no upper half is ever read stale (the strict interpreter flags a read of a dropped half) */
      EMIT(c, 574, OP_D(d), OP_I(0));
      EMIT(c, f.ld, OP_DL(d), OP_I(0), OP_I(f.ctrl), OP_U(2 * slot, 8), OP_I(0), OP_S(idx), OP_I(0), OP_I(imm), OP_I(f.size));
      *valp(c, &in->def, comp0) = (struct val){.k = VK_REG, .v = d, .sub = bits, .zx = 1};
      return;
   } else
      EMIT(c, f.ld, OP_D(d), OP_I(0), OP_I(f.ctrl), OP_U(2 * slot, 8), OP_I(0), OP_S(idx), OP_I(0), OP_I(imm), OP_I(f.size));
   *valp(c, &in->def, comp0) = (struct val){.k = VK_REG, .v = d, .sub = bits < 32 ? bits : 0};
}

/* the data register of a store: a scalar (S operand) or a register tuple */
static void store_one(struct ctx *c, nir_intrinsic_instr *in, unsigned slot, unsigned n, unsigned comp0, uint32_t extra)
{
   struct mform f;
   nir_def *src = in->src[0].ssa;
   unsigned bits = src->bit_size;
   if (!mem_form(c, bits, n, &f))
      return;
   struct val dv[4];
   for (unsigned k = 0; k < n; k++) {
      dv[k] = *valp(c, src, comp0 + k);
      if (dv[k].k == VK_NONE) {
         unsup(c, "internal: store data has no value");
         return;
      }
   }
   unsigned data, tupn = f.tup;
   if (tupn) {
      bool same = dv[0].k == VK_REG && dv[0].tup && !dv[0].b;
      for (unsigned k = 0; same && k < n; k++)
         same = dv[k].k == VK_REG && dv[k].tup && dv[k].v == dv[0].v && dv[k].comp == k;
      if (same && agx3_vreg_class(c->f, dv[0].v) == (tupn == 2 ? RC_PAIR : RC_QUAD)) {
         data = dv[0].v;                         /* the tuple is stored as the load left it: no copies */
      } else {
         unsigned r[4];
         for (unsigned k = 0; k < n; k++)
            if (dv[k].b) {
               unsup(c, "storing a boolean inside a vector");
               return;
            }
         gather(c, dv, n, r);
         data = new_tuple(c, tupn);
         struct agx3_op ops[5];
         ops[0] = OP_DT(data, tupn);
         for (unsigned k = 0; k < n; k++)
            ops[1 + k] = OP_S(r[k]);
         emit_ops(c, AGX3_ID_QBUILD, ops, 1 + n);
      }
   } else if (dv[0].b) {
      /* NIR's true is ~0u, the hardware's is 1: a boolean stored as data is 0 - b */
      unsigned z = mat_const(c, 0), b0;
      gather(c, dv, 1, &b0);
      data = agx3_new_vreg(c->f);
      EMIT(c, 12592, OP_D(data), OP_I(0), OP_S(z), OP_I(0), OP_S(b0), OP_I(0));
   } else if (dv[0].k == VK_SR && bits == 32) {
      /* thread id as store data: fresh rld + `iadd 0` (the shape of kernel g5_sr_tid_x) */
      unsigned r = fresh_rld(c, dv[0].v);
      data = agx3_new_vreg(c->f);
      EMIT(c, 11079, OP_D(data), OP_I(0), OP_I(0), OP_S(r), OP_I(0));
   } else {
      gather(c, dv, 1, &data);
   }
   unsigned sh, idx;
   f.size = mem_unit(in, 2, extra, f.size, &sh);
   uint32_t imm;
   if (!addr_operands(c, in, 2, sh, 0, extra, &idx, &imm))
      return;
   struct agx3_op d = bits < 32 ? OP_SL(data) : tupn ? OP_ST(data, tupn) : OP_S(data);
   EMIT(c, f.st, d, OP_I(0), OP_I(f.ctrl), OP_U(2 * slot, 8), OP_I(0), OP_S(idx), OP_I(0), OP_I(imm), OP_I(f.size));
}

/* GG6SPEC 7.3 (AGX3_GG_SO): load_global / store_global (and the _2x32 forms).  Apple's per-lane pointer code (oracle ~/gg6foracle glob2.metal, rows capg_rows_glob.tsv) is the SSBO access with
 * the same id and control word and a register pair R<n>_R<n+1> in the base operand.  The base pair is built from the 64-bit address (pack_64_2x32_split / pack_64_2x32 of two 32-bit values, the
 * form nir_lower_int64 leaves) or the vec2 of a _2x32 access; the index register is a constant (component offset / element size), the immediate 0. */
static bool global_pair(struct ctx *c, nir_def *a, unsigned *pair)
{
   struct val dv[2];
   if (a->bit_size == 32 && a->num_components == 2) {
      dv[0] = *valp(c, a, 0);
      dv[1] = *valp(c, a, 1);
   } else if (a->bit_size == 64 && a->num_components == 1 && nir_def_instr(a)->type == nir_instr_type_alu) {
      nir_alu_instr *alu = nir_instr_as_alu(nir_def_instr(a));
      if (alu->op == nir_op_pack_64_2x32_split) {
         dv[0] = *valp(c, alu->src[0].src.ssa, alu->src[0].swizzle[0]);
         dv[1] = *valp(c, alu->src[1].src.ssa, alu->src[1].swizzle[0]);
      } else if (alu->op == nir_op_pack_64_2x32) {
         dv[0] = *valp(c, alu->src[0].src.ssa, alu->src[0].swizzle[0]);
         dv[1] = *valp(c, alu->src[0].src.ssa, alu->src[0].swizzle[1]);
      } else {
         unsup(c, "global address made by %s (only pack_64_2x32 / pack_64_2x32_split of two 32-bit values)", nir_op_infos[alu->op].name);
         return false;
      }
   } else {
      unsup(c, "global address of %u x %u bits that is not a packed pair", a->num_components, a->bit_size);
      return false;
   }
   if (dv[0].k == VK_NONE || dv[1].k == VK_NONE || dv[0].b || dv[1].b) {
      unsup(c, "internal: global address halves have no value");
      return false;
   }
   if (dv[0].k == VK_REG && dv[0].tup && dv[1].k == VK_REG && dv[1].tup && dv[0].v == dv[1].v && dv[0].comp == 0 && dv[1].comp == 1 && agx3_vreg_class(c->f, dv[0].v) == RC_PAIR) {
      *pair = dv[0].v;                          /* a pointer as a 64-bit load left it */
      return true;
   }
   unsigned r[2];
   gather(c, dv, 2, r);
   *pair = new_tuple(c, 2);
   struct agx3_op ops[3] = {OP_DT(*pair, 2), OP_S(r[0]), OP_S(r[1])};
   emit_ops(c, AGX3_ID_QBUILD, ops, 3);
   return true;
}

/* address = base + (ext(x) << k) | base + ext(x) * 2^k | base + const | base: -> the base pointer def, the 32-bit index scalar (has_x) and its shift, or the constant byte offset.
 * ext = u2u64, or i2i64 of a value range analysis bounds below 2^31 (the index register is an unsigned 32-bit element index) */
static bool global_addr(struct ctx *c, nir_def *a, nir_def **base, nir_scalar *x, bool *has_x, unsigned *k, uint64_t *cbytes)
{
   *base = a; *has_x = false; *k = 0; *cbytes = 0;
   if (a->bit_size != 64 || nir_def_instr(a)->type != nir_instr_type_alu || nir_instr_as_alu(nir_def_instr(a))->op != nir_op_iadd)
      return true;
   nir_alu_instr *add = nir_instr_as_alu(nir_def_instr(a));
   for (unsigned side = 0; side < 2; side++) {
      nir_def *b = add->src[side].src.ssa, *o = add->src[!side].src.ssa;
      nir_instr *bi = nir_def_instr(b);
      if (bi->type != nir_instr_type_alu || (nir_instr_as_alu(bi)->op != nir_op_pack_64_2x32_split && nir_instr_as_alu(bi)->op != nir_op_pack_64_2x32))
         continue;
      *base = b;
      nir_scalar os = nir_scalar_resolved(o, 0);
      if (nir_scalar_is_const(os)) {
         *cbytes = nir_scalar_as_uint(os);
         return true;
      }
      if (nir_scalar_is_alu(os) && (nir_scalar_alu_op(os) == nir_op_ishl || nir_scalar_alu_op(os) == nir_op_imul)) {
         nir_scalar m = nir_scalar_chase_alu_src(os, 1);
         if (!nir_scalar_is_const(m))
            break;
         uint64_t mv = nir_scalar_as_uint(m);
         if (nir_scalar_alu_op(os) == nir_op_imul) {
            if (!mv || (mv & (mv - 1)))
               break;
            mv = (uint64_t)__builtin_ctzll(mv);
         }
         *k = (unsigned)mv;
         os = nir_scalar_chase_alu_src(os, 0);
      }
      if (nir_scalar_is_alu(os) && (nir_scalar_alu_op(os) == nir_op_u2u64 || nir_scalar_alu_op(os) == nir_op_i2i64)) {
         nir_scalar xs = nir_scalar_chase_alu_src(os, 0);
         if (nir_scalar_alu_op(os) == nir_op_i2i64) {
            struct hash_table *ht = _mesa_pointer_hash_table_create(NULL);
            uint32_t ub = nir_unsigned_upper_bound(c->impl->function->shader, ht, xs);
            _mesa_hash_table_destroy(ht, NULL);
            bool gid = nir_scalar_is_intrinsic(xs) && nir_scalar_intrinsic_op(xs) == nir_intrinsic_load_global_invocation_id;   /* grids stay below 2^31 threads */
            if (ub > 0x7fffffffu && !gid)
               break;
         }
         *x = xs; *has_x = true;
         return true;
      }
      break;
   }
   unsup(c, "global address form (only pointer + (32-bit index << k), pointer + constant, or a pointer)");
   return false;
}

static void global_access(struct ctx *c, nir_intrinsic_instr *in, bool store)
{
   nir_def *data = store ? in->src[0].ssa : &in->def;
   nir_def *addr = store ? in->src[1].ssa : in->src[0].ssa, *base;
   unsigned bits = data->bit_size, n = data->num_components, pair, k;
   nir_scalar xs = {0};
   bool has_x;
   uint64_t cbytes;
   if (store && nir_intrinsic_write_mask(in) != (1u << n) - 1) {
      unsup(c, "%s with a partial write mask", nir_intrinsic_infos[in->intrinsic].name);
      return;
   }
   if (!global_addr(c, addr, &base, &xs, &has_x, &k, &cbytes) || !global_pair(c, base, &pair))
      return;
   unsigned parts = (n == 3 && bits == 32) ? 3 : 1, pn = parts == 3 ? 1 : n;
   if (has_x && parts == 3) {
      unsup(c, "a vec3 global access with an index register (the scalar split needs the immediate form)");
      return;
   }
   for (unsigned q = 0; q < parts && !c->failed; q++) {
      struct mform f;
      if (!mem_form(c, bits, pn, &f))
         return;
      unsigned idx;
      if (has_x) {
         if (f.size != (1u << k)) {
            unsup(c, "global index shift %u for an element of %u bytes", k, f.size);
            return;
         }
         struct val xv = *valp(c, xs.def, xs.comp);
         if (xv.k == VK_NONE || xv.b) {
            unsup(c, "internal: global index has no value");
            return;
         }
         gather(c, &xv, 1, &idx);
      } else {
         uint64_t b = cbytes + 4u * q;
         if (b % f.size || b / f.size > 0xffffffffu) {
            unsup(c, "global constant offset %llu not a multiple of the %u-byte element", (unsigned long long)b, f.size);
            return;
         }
         idx = mat_const(c, (uint32_t)(b / f.size));
      }
      if (!store) {
         if (bits < 32) {
            unsigned d = agx3_new_vreg(c->f);
            EMIT(c, 574, OP_D(d), OP_I(0));
            EMIT(c, f.ld, OP_DL(d), OP_I(0), OP_I(f.ctrl), OP_ST(pair, 2), OP_I(0), OP_S(idx), OP_I(0), OP_I(0), OP_I(f.size));
            *valp(c, &in->def, 0) = (struct val){.k = VK_REG, .v = d, .sub = bits, .zx = 1};
         } else if (f.tup) {
            unsigned r = new_tuple(c, f.tup);
            EMIT(c, f.ld, OP_DT(r, f.tup), OP_I(0), OP_I(f.ctrl), OP_ST(pair, 2), OP_I(0), OP_S(idx), OP_I(0), OP_I(0), OP_I(f.size));
            for (unsigned j = 0; j < n; j++)
               *valp(c, &in->def, j) = (struct val){.k = VK_REG, .v = r, .tup = 1, .comp = j};
         } else {
            unsigned d = agx3_new_vreg(c->f);
            EMIT(c, f.ld, OP_D(d), OP_I(0), OP_I(f.ctrl), OP_ST(pair, 2), OP_I(0), OP_S(idx), OP_I(0), OP_I(0), OP_I(f.size));
            *valp(c, &in->def, q) = (struct val){.k = VK_REG, .v = d};
         }
         continue;
      }
      struct val dv[4];
      for (unsigned j = 0; j < pn; j++) {
         dv[j] = *valp(c, data, (parts == 3 ? q : 0) + j);
         if (dv[j].k == VK_NONE || dv[j].b) {
            unsup(c, dv[j].b ? "storing a boolean through a global pointer" : "internal: store data has no value");
            return;
         }
      }
      unsigned r[4], d;
      gather(c, dv, pn, r);
      if (f.tup) {
         d = new_tuple(c, f.tup);
         struct agx3_op ops[5];
         ops[0] = OP_DT(d, f.tup);
         for (unsigned j = 0; j < pn; j++)
            ops[1 + j] = OP_S(r[j]);
         emit_ops(c, AGX3_ID_QBUILD, ops, 1 + pn);
      } else
         d = r[0];
      struct agx3_op dop = bits < 32 ? OP_SL(d) : f.tup ? OP_ST(d, f.tup) : OP_S(d);
      EMIT(c, f.st, dop, OP_I(0), OP_I(f.ctrl), OP_ST(pair, 2), OP_I(0), OP_S(idx), OP_I(0), OP_I(0), OP_I(f.size));
   }
}

/* per-lane atomics (kernels g3_atoml_*): add 0, umin 4, smin 5, umax 6, smax 7, and 8, or 9, xor a; no result */
static bool atomic_code(nir_atomic_op op, unsigned *code)
{
   switch (op) {
   case nir_atomic_op_iadd: *code = 0; return true;
   case nir_atomic_op_umin: *code = 4; return true;
   case nir_atomic_op_imin: *code = 5; return true;
   case nir_atomic_op_umax: *code = 6; return true;
   case nir_atomic_op_imax: *code = 7; return true;
   case nir_atomic_op_iand: *code = 8; return true;
   case nir_atomic_op_ior: *code = 9; return true;
   case nir_atomic_op_ixor: *code = 0xa; return true;
   default: return false;
   }
}

#define E3_NOTE "(the open-questions list E3)"
#define R2_NOTE "(kernel inputs and uniform buffers: only push constants are modelled, by raw pointer-table slots; the open-questions list R2 is answered for raw slots, not for these)"



/* ---------------------------------------------------------------- s2a: vertex stage (docs/VERTEX.md) ----------------------------------------------------------------
 * The compiler writes ONLY the body of a vertex program: the values of the attributes arrive in the registers the base capture's fetch template left them in (VFETCH pseudo: the values
 * are pinned there), the body computes, and every output component the captured output block reads is copied into the register that block reads (a copy into a pinned value: the
 * allocator coalesces it away when the computation already wrote that register) and kept alive to the end (VUSE). No `end`, no output store, no uniform-destination instruction: the
 * captured block (copy U <- R with token, uvst) is appended by the Python driver, verbatim. */
static void pin_vreg(struct ctx *c, unsigned v, unsigned reg)
{
   if (c->f->npins == 64) {
      unsup(c, "more than 64 pinned vertex values");
      return;
   }
   c->f->pins[c->f->npins].v = v;
   c->f->pins[c->f->npins++].reg = reg;
}

static int vabi_in(unsigned loc, unsigned comp)
{
   for (unsigned k = 0; k < agx3_vabi.nin; k++)
      if (agx3_vabi.in[k].loc == loc && agx3_vabi.in[k].comp == comp)
         return (int)k;
   return -1;
}

/* general mode: the attribute is fetched with fewer components than the shader reads; the missing ones are the D3D defaults (x y z = 0, w = 1) */
/* D3D defaults of a vertex input the fetch does not supply: a missing component of a fetched attribute (general mode) and, D.17, an input with no input-layout element at all (any mode:
 * D3D11 apps through D3D11On12 bind layouts that lack an element the shader declares; 098 DWM "location 0 component 0 is not fetched ... the template fetches 0 components") read x y z = 0,
 * w = 1 (integer 1 for an integer input).  A base template's fetched attribute with a component it does not fetch stays refused (the base layout is fixed). */
static bool vabi_default(nir_intrinsic_instr *in, unsigned loc, unsigned comp, uint32_t *bits)
{
   bool fetched = false;
   for (unsigned k = 0; k < agx3_vabi.nin; k++)
      if (agx3_vabi.in[k].loc == loc)
         fetched = true;
   if (fetched && !agx3_vabi.generic)
      return false;
   nir_alu_type t = nir_alu_type_get_base_type(nir_intrinsic_dest_type(in));
   *bits = comp == 3 ? ((t == nir_type_int || t == nir_type_uint) ? 1u : 0x3f800000u) : 0u;
   return true;
}

static int vabi_out(unsigned loc, unsigned comp)
{
   for (unsigned k = 0; k < agx3_vabi.nout; k++)
      if (agx3_vabi.out[k].loc == loc && agx3_vabi.out[k].comp == comp)
         return (int)k;
   return -1;
}

static void vert_prologue(struct ctx *c)
{
   for (unsigned k = 0; k < 32; k++)
      c->vin_v[k] = ~0u;
   nir_foreach_block(block, c->impl)
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_input)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         unsigned loc = nir_intrinsic_io_semantics(in).location - VERT_ATTRIB_GENERIC0, comp = nir_intrinsic_component(in);
         int k = vabi_in(loc, comp);
         uint32_t dflt;
         if (k < 0 && vabi_default(in, loc, comp, &dflt))
            continue;
         if (k < 0) {
            unsup(c, "vertex attribute location %u component %u is not fetched by the base capture's fetch template (the template fetches %u components; docs/VERTEX.md)", loc, comp, agx3_vabi.nin);
            return;
         }
         if (c->vin_v[k] == ~0u) {
            c->vin_v[k] = agx3_new_vreg(c->f);
            pin_vreg(c, c->vin_v[k], agx3_vabi.in[k].reg);
         }
      }
   struct agx3_op ops[AGX3_MAX_OPS];
   unsigned n = 0;
   for (unsigned k = 0; k < 32; k++) {
      if (c->vin_v[k] == ~0u)
         continue;
      ops[n++] = OP_D(c->vin_v[k]);
      ops[n++] = OP_I(0);
      if (n == 12) {
         agx3_emit(c->f, 0, AGX3_ID_VFETCH, n, ops);
         n = 0;
      }
   }
   if (n)
      agx3_emit(c->f, 0, AGX3_ID_VFETCH, n, ops);
}

static void vert_intrinsic(struct ctx *c, nir_intrinsic_instr *in)
{
   switch (in->intrinsic) {
   case nir_intrinsic_load_input: {
      unsigned loc = nir_intrinsic_io_semantics(in).location - VERT_ATTRIB_GENERIC0, comp = nir_intrinsic_component(in);
      int k = vabi_in(loc, comp);
      uint32_t dflt;
      if (k < 0 && vabi_default(in, loc, comp, &dflt)) {
         *valp(c, &in->def, 0) = (struct val){.k = VK_CONST, .v = dflt};
         return;
      }
      if (k < 0 || c->vin_v[k] == ~0u) {
         unsup(c, "internal: attribute %u.%u has no fetched register", loc, comp);
         return;
      }
      *valp(c, &in->def, 0) = (struct val){.k = VK_REG, .v = c->vin_v[k]};
      return;
   }
   case nir_intrinsic_store_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(in);
      unsigned loc;
      /* GG4SPEC C.2: SV_ClipDistance / SV_CullDistance component idx is exported as component idx % 4 of varying location clip_loc / cull_loc + idx / 4 (agx3c.h); the cull value is the indicator (c < 0) ? 1.0 : 0.0 */
      if (((sem.location >= VARYING_SLOT_CLIP_DIST0 && sem.location <= VARYING_SLOT_CLIP_DIST1) || (sem.location >= VARYING_SLOT_CULL_DIST0 && sem.location <= VARYING_SLOT_CULL_DIST1))) {
         bool cull = sem.location >= VARYING_SLOT_CULL_DIST0;
         unsigned idx = (sem.location - (cull ? VARYING_SLOT_CULL_DIST0 : VARYING_SLOT_CLIP_DIST0)) * 4 + nir_intrinsic_component(in);
         if (idx >= (cull ? agx3_opts.vs_ncull : agx3_opts.vs_nclip) || valp(c, in->src[0].ssa, 0)->k == VK_UNDEF)
            return;
         if (in->src[0].ssa->num_components != 1 || in->src[0].ssa->bit_size != 32) { unsup(c, "clip / cull distance store of %u x %u bits", in->src[0].ssa->num_components, in->src[0].ssa->bit_size); return; }
         int k = vabi_out(1 + (cull ? agx3_opts.vs_cull_loc : agx3_opts.vs_clip_loc) + idx / 4, idx % 4);
         if (cull && agx3_opts.vs_cullval_loc) {     /* CULLRD: the raw value too, for the pixel stage's explicit SV_CullDistance reads */
            int kr = vabi_out(agx3_opts.vs_cullval_loc + idx / 4, idx % 4);
            struct val vr = *valp(c, in->src[0].ssa, 0);
            if (kr >= 0 && vr.k != VK_NONE && !vr.b && vr.k != VK_FF && vr.k != VK_FCMP) { c->vout[kr].set = true; c->vout[kr].v = vr; }
         }
         if (k < 0) return;           /* the pixel stage does not read it */
         struct val v = *valp(c, in->src[0].ssa, 0);
         if (v.k == VK_NONE || v.b || v.k == VK_FF || v.k == VK_FCMP) { unsup(c, "clip / cull distance is undefined or a boolean"); return; }
         if (cull) {
            unsigned r, d = agx3_new_vreg(c->f), zero = mat_const(c, 0), one = mat_const(c, 0x3f800000u), zero2 = mat_const(c, 0);
            gather(c, &v, 1, &r);
            if (c->failed) return;
            EMIT(c, 10605, OP_D(d), OP_I(0), OP_I(1), OP_S(r), OP_I(0), OP_S(zero), OP_I(0), OP_S(one), OP_I(0), OP_S(zero2), OP_I(0));
            v = (struct val){.k = VK_REG, .v = d};
         }
         c->vout[k].set = true;
         c->vout[k].v = v;
         return;
      }
      if (sem.location == VARYING_SLOT_LAYER && vabi_out(AGX3_VABI_LAYER, 0) >= 0) {
         /* LAYERED4 (GSLAYERHW): the hardware layer, the LAST output slot: min(layer, vs_layer_max) as Apple's vs_lay8 (op12300 umin, cc 9, K from a register: 0xffff there, n - 1 here so the hardware never
          * sees a layer outside the array) */
         int k = vabi_out(AGX3_VABI_LAYER, 0);
         struct val v = *valp(c, in->src[0].ssa, 0);
         unsigned r, d = agx3_new_vreg(c->f), K = mat_const(c, agx3_opts.vs_layer_max);
         if (in->src[0].ssa->num_components != 1 || in->src[0].ssa->bit_size != 32 || v.k == VK_UNDEF || v.k == VK_NONE || v.b || v.k == VK_FF || v.k == VK_FCMP) { unsup(c, "hardware layer: not a defined 32-bit integer"); return; }
         gather(c, &v, 1, &r);
         if (c->failed) return;
         EMIT(c, 12300, OP_D(d), OP_I(0), OP_I(0x9), OP_S(r), OP_I(0), OP_S(K), OP_I(0), OP_S(r), OP_I(0), OP_S(K), OP_I(0));
         c->vout[k].set = true;
         c->vout[k].v = (struct val){.k = VK_REG, .v = d};
         return;
      }
      if (valp(c, in->src[0].ssa, 0)->k == VK_UNDEF && sem.location != VARYING_SLOT_POS && !(sem.location >= VARYING_SLOT_VAR0 && sem.location < VARYING_SLOT_VAR0 + 32))
         return;           /* the other members of gl_PerVertex (point size, clip / cull distance) are copied out undefined by the I/O lowering: not written by the shader */
      if (sem.location == VARYING_SLOT_POS)
         loc = 0;
      else if (sem.location >= VARYING_SLOT_VAR0 && sem.location < VARYING_SLOT_VAR0 + 32)
         loc = 1 + sem.location - VARYING_SLOT_VAR0;
      else if (sem.location == VARYING_SLOT_VIEWPORT && vabi_out(AGX3_VPOUT_LOC, 0) >= 0)
         loc = AGX3_VPOUT_LOC;      /* GEO4 (VPARRAY): the passthrough vertex program's hardware viewport select, a plain 32-bit export in the LAST slot */
      else {
         unsup(c, "vertex output slot %u (only gl_Position and user varyings: point size / clip distance / layer have captures but the output block of the base capture is fixed)", sem.location);
         return;
      }
      unsigned comp = nir_intrinsic_component(in);
      if (in->src[0].ssa->num_components != 1 || in->src[0].ssa->bit_size != 32) {
         unsup(c, "vertex store_output of %u x %u bits", in->src[0].ssa->num_components, in->src[0].ssa->bit_size);
         return;
      }
      int k = vabi_out(loc, comp);
      if (k < 0 && agx3_vabi.generic && loc)
         return;                      /* general mode: a varying component the pixel stage does not read is not exported */
      if (k < 0) {
         unsup(c, "vertex output %s component %u is not exported by the base capture's output block", loc ? "varying" : "gl_Position", comp);
         return;
      }
      struct val v = *valp(c, in->src[0].ssa, 0);
      if (v.k == VK_UNDEF || v.k == VK_NONE || v.b || v.k == VK_FF || v.k == VK_FCMP) {
         unsup(c, "vertex output component is undefined or a boolean");
         return;
      }
      c->vout[k].set = true;
      c->vout[k].v = v;
      return;
   }
   case nir_intrinsic_load_vertex_id:          /* gaps item 1: SR_VERTEXID includes the base vertex (r3_basevertex); the D3D zero base is `vertex_id - first_vertex` in the NIR */
      *valp(c, &in->def, 0) = (struct val){.k = VK_SR, .v = SR_VERTEXID};
      return;
   case nir_intrinsic_load_first_vertex:
      *valp(c, &in->def, 0) = (struct val){.k = VK_DP, .v = AGX3_VS_UNI_FIRST_VERTEX + (c->vtex ? 4u : 0u)};
      return;
   case nir_intrinsic_load_base_instance:
      *valp(c, &in->def, 0) = (struct val){.k = VK_DP, .v = AGX3_VS_UNI_BASE_INSTANCE + (c->vtex ? 4u : 0u)};
      return;
   case nir_intrinsic_load_instance_id:       /* NIR's instance id excludes the base instance (nir_lower_system_values adds load_base_instance for Vulkan's InstanceIndex); SR_INSTID excludes it too (r3_baseinst) */
      *valp(c, &in->def, 0) = (struct val){.k = VK_SR, .v = SR_INSTID};
      return;
   default:
      unsup(c, "vertex intrinsic %s (point size / layer / viewport index have captures but the output block of the base is fixed)", nir_intrinsic_infos[in->intrinsic].name);
      return;
   }
}

static void vert_epilogue(struct ctx *c)
{
   unsigned ov[48], tmp_of[32];
   for (unsigned k = 0; k < 32; k++)
      tmp_of[k] = ~0u;
   for (unsigned k = 0; k < agx3_vabi.nout; k++) {
      if (!c->vout[k].set && agx3_vabi.generic && agx3_vabi.out[k].loc == 1 + 31u && agx3_vabi.out[k].comp == 0 &&
          c->vout[2].set && c->vout[3].set) {
         /* ZONLYPIPE: the pixel stage's SV_Position.z varying (lower_zpos_ps, VAR31.x) = z / w of the position outputs 2 and 3 (the noperspective value: NDC z; the default viewport depth range 0..1) */
         unsigned rz, rw, rr = agx3_new_vreg(c->f), d = agx3_new_vreg(c->f);
         gather(c, &c->vout[2].v, 1, &rz);
         gather(c, &c->vout[3].v, 1, &rw);
         if (c->failed)
            return;
         EMIT(c, 3680, OP_D(rr), OP_I(0), OP_S(rw), OP_I(0));
         EMIT(c, 3312, OP_D(d), OP_I(0), OP_S(rz), OP_I(0), OP_S(rr), OP_I(0));
         c->vout[k].set = true;
         c->vout[k].v = (struct val){.k = VK_REG, .v = d};
         continue;
      }
      if (!c->vout[k].set && agx3_vabi.out[k].loc == AGX3_VABI_PSIZE) {
         c->vout[k].set = true;                 /* GSPOINT (POINTS): D3D has no point size; every point is one pixel */
         c->vout[k].v = (struct val){.k = VK_CONST, .v = 0x3f800000u};
         continue;
      }
      if (!c->vout[k].set && agx3_vabi.generic && agx3_vabi.out[k].loc) {
         c->vout[k].set = true;                 /* general mode: a varying the pixel stage reads and the vertex shader does not write is exported as 0 (undefined in D3D12) */
         c->vout[k].v = (struct val){.k = VK_CONST, .v = 0};
         continue;
      }
      if (!c->vout[k].set) {
         if (agx3_vabi.out[k].loc) {
            /* D3D12: a component of a stage output the shader does not write is undefined (a float3 TEXCOORD leaves .w undefined), so the fixed output block of the base exports 0 for it.
             * gl_Position components are never optional: refused */
            c->vout[k].set = true;
            c->vout[k].v = (struct val){.k = VK_CONST, .v = 0};
            continue;
         }
         unsup(c, "the base capture's output block exports gl_Position component %u but the shader does not write it", agx3_vabi.out[k].comp);
         return;
      }
   }
   /* an attribute forwarded unchanged to an output is first copied into a value of its own (the live-in register may be needed by another output's register: a swizzle is a permutation of the
    * pinned registers); the allocator coalesces the copy away when the registers agree */
   for (unsigned k = 0; k < agx3_vabi.nout; k++) {
      struct val *v = &c->vout[k].v;
      for (unsigned q = 0; q < 32 && v->k == VK_REG && !v->tup; q++)
         if (c->vin_v[q] == v->v) {
            if (tmp_of[q] == ~0u) {
               tmp_of[q] = agx3_new_vreg(c->f);
               EMIT(c, 11079, OP_D(tmp_of[q]), OP_I(0), OP_I(0), OP_S(v->v), OP_I(0));
            }
            v->v = tmp_of[q];
            break;
         }
   }
   for (unsigned k = 0; k < agx3_vabi.nout; k++) {
      unsigned r;
      gather(c, &c->vout[k].v, 1, &r);
      if (c->failed)
         return;
      ov[k] = agx3_new_vreg(c->f);
      pin_vreg(c, ov[k], agx3_vabi.out[k].reg);
      EMIT(c, 11079, OP_D(ov[k]), OP_I(0), OP_I(0), OP_S(r), OP_I(0));
   }
   struct agx3_op ops[AGX3_MAX_OPS];
   unsigned n = 0;
   for (unsigned k = 0; k < agx3_vabi.nout; k++) {
      ops[n++] = OP_S(ov[k]);
      ops[n++] = OP_I(0);
      if (n == 12) {
         agx3_emit(c->f, 0, AGX3_ID_VUSE, n, ops);
         n = 0;
      }
   }
   if (n)
      agx3_emit(c->f, 0, AGX3_ID_VUSE, n, ops);
}


#define E21_1 "(E21.1: the black box loses the destination token of uniform-register writes, which this stage needs; the open-questions list)"
/* ---- pixel textures without the template (CAPTURE-G-COMPILER.md section 12): every texture instruction goes through the compute E1 path (stage the coordinates with
 * `copy U<w>/4 <- R` into U16.., then the texture instruction), with the fragment descriptor pairs of the fs_tex record: texture-state array U0/8, sampler array U2/8 (agx3_binding.h).
 * Apple's pixel programs (oracle corpus O, 100 programs) have the same shape; their Load names sampler element (number of samplers + 1) (66 / 66 oracle Load rows), and
 * `pixwait #0x1, #0x200` (op14764) comes once, in front of the first texture instruction (102 programs). Texture index = the t register, sampler index = the s register (the
 * non-compact pixel binding: descriptor set 0, binding = register). */
static bool ps_gentex_scan(struct ctx *c)
{
   unsigned ns = 0;
   nir_foreach_variable_with_modes(var, c->impl->function->shader, nir_var_uniform)
      if (glsl_type_is_sampler(glsl_without_array(var->type)) && var->data.binding + 1 > ns)
         ns = var->data.binding + 1;
   ns = agx3_opts.bl_nsmp;            /* BINDLIM: the samplers are dense; Apple's Load sampler is their count + 1 (oracle tex127: 3 samplers -> #4) */
   c->ps_gentex = true;
   nir_foreach_block(block, c->impl)
      nir_foreach_instr(instr, block)
      {
         if (instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_ubo)
            c->ps_reads_cbv = true;
         if (instr->type == nir_instr_type_tex)
            c->ps_ntex++;
      }
   /* P9HANG.md round 2: the AGX3_TEX8 forms apply to a program with more than 4 samples (every pixel program that ran on the M5 had at most 4: its code stays byte-identical) or, with
    * AGX3_TEX8_ALWAYS, to every program with 2 or more */
   c->tex8 = c->ps_ntex >= 5 || (c->ps_ntex >= 2 && (agx3_opts.tex8 & AGX3_TEX8_ALWAYS)) ? agx3_opts.tex8 : 0;
   c->tex_on = false;
   c->u_tex = 0;
   c->u_smp = 2;
   c->load_smp = ns + 1;
   return true;
}
/* ---- s2a texture (docs/FRAGMENT.md S2-4) ----
 * Allowed: ONE `texture(sampler2D, uv)` (implicit lod, 2-D, float) whose coordinate is exactly the interpolated vec2 of one varying location: the captured fs_tex (code/a5be49b55f4dc6b1) computes it
 * with `f32mul U <- interpolant * (1/w)` into uniform registers (a form whose destination token the black box loses: E21.1), so that staging + the sample are a TEMPLATE (the Python driver puts the
 * captured block, verbatim where it must be, in front of our code). This code sees the sample as four values pinned to R0..R3. Own coordinates (uv * 2, offsets, lod): refused, E23.1. */
/* section 19: the shader writes SV_Depth and the key keeps it (the depth frame needs the general texture path: the fs_tex template owns the pixel-order wait) */
static bool writes_depth(struct ctx *c)
{
   if (agx3_opts.no_depth_out)
      return false;
   nir_foreach_block(block, c->impl)
      nir_foreach_instr(instr, block)
         if (instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_store_output &&
             nir_intrinsic_io_semantics(nir_instr_as_intrinsic(instr)).location == FRAG_RESULT_DEPTH)
            return true;
   return false;
}
/* section 19: a discard with a texture: the frame needs the general texture path too (the fs_tex template has no frame); a shader with the old top-level alpha test and the template
 * was refused before, so no passing program changes */
static bool has_discard(struct ctx *c)
{
   nir_foreach_block(block, c->impl)
      nir_foreach_instr(instr, block)
         if (instr->type == nir_instr_type_intrinsic && (nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_demote_if || nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_terminate_if))
            return true;
   return false;
}
static bool tex_scan(struct ctx *c)
{
   nir_tex_instr *tex = NULL;
   nir_foreach_block(block, c->impl)
      nir_foreach_instr(instr, block)
         if (instr->type == nir_instr_type_tex) {
            if (tex && agx3_opts.frag_texture)
               return ps_gentex_scan(c);
            if (tex) {
               unsup(c, "more than one texture sample in a fragment shader (the captured fs_tex has one)");
               return false;
            }
            tex = nir_instr_as_tex(instr);
         }
   if (!tex && agx3_opts.frag_texture) {
      nir_foreach_block(block, c->impl)
         nir_foreach_instr(instr, block)
            if (instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_ubo && nir_src_is_const(nir_instr_as_intrinsic(instr)->src[0]) &&
                nir_src_as_uint(nir_instr_as_intrinsic(instr)->src[0]) == AGX3_PS_TSTATE_UBO)
               return ps_gentex_scan(c);      /* TEXOPS: only size queries: the texture-state array U0/8 is the general path's binding */
   }
   if (!tex)
      return true;
   if (agx3_opts.frag_texture && (writes_depth(c) || has_discard(c))) {
      c->tex_kind = 0;
      return ps_gentex_scan(c);
   }
   if (!agx3_opts.frag_texture) {
      unsup(c, "texture sample in a fragment shader (the coordinates go through `f32mul` into a uniform register, as the captured fs_tex does) %s; the texture template is selected with --sample-template", E21_1);
      return false;
   }
   if ((tex->op != nir_texop_tex && tex->op != nir_texop_txl && tex->op != nir_texop_txb) || tex->sampler_dim != GLSL_SAMPLER_DIM_2D || tex->is_array || tex->is_shadow || tex->dest_type != nir_type_float32 || tex->coord_components != 2) {
      c->tex_kind = 0;
      return ps_gentex_scan(c);      /* not the template's shape: the general path (section 12) */
   }
   nir_def *coord = NULL;
   for (unsigned k = 0; k < tex->num_srcs; k++) {
      switch (tex->src[k].src_type) {
      case nir_tex_src_coord: coord = tex->src[k].src.ssa; break;
      case nir_tex_src_texture_deref: case nir_tex_src_sampler_deref: break;
      case nir_tex_src_lod: case nir_tex_src_bias: {
         /* E9 (g_r_tex9, r_tex_lod): the sample's operand 4 is the immediate-float code of the constant: level 1.0 = #0x40 / 2.0 = #0x80 (operand 3 #0x21e904), bias 4.0 = #0x100 (#0x21e884);
          * other constants have no capture (the code of 0.5 / 3.0 / 8.0 is not shown), nor does a register lod */
         float v = nir_src_is_const(tex->src[k].src) ? nir_src_as_float(tex->src[k].src) : -1.0f;
         if (tex->src[k].src_type == nir_tex_src_lod && v == 1.0f) c->tex_kind = 1;
         else if (tex->src[k].src_type == nir_tex_src_lod && v == 2.0f) c->tex_kind = 2;
         else if (tex->src[k].src_type == nir_tex_src_bias && v == 4.0f) c->tex_kind = 3;
         else {
            c->tex_kind = 0;
            return ps_gentex_scan(c);      /* not the template's shape: the general path (section 12) */
         }
         break;
      }
      case nir_tex_src_offset:
         {
            int64_t ov[2] = {-99, -99};
            nir_alu_instr *va = nir_def_instr(tex->src[k].src.ssa)->type == nir_instr_type_alu ? nir_instr_as_alu(nir_def_instr(tex->src[k].src.ssa)) : NULL;
            if (nir_src_is_const(tex->src[k].src) && nir_src_num_components(tex->src[k].src) == 2) {
               ov[0] = nir_src_comp_as_int(tex->src[k].src, 0); ov[1] = nir_src_comp_as_int(tex->src[k].src, 1);
            } else if (va && va->op == nir_op_vec2 && nir_src_is_const(va->src[0].src) && nir_src_is_const(va->src[1].src)) {
               ov[0] = nir_src_comp_as_int(va->src[0].src, va->src[0].swizzle[0]); ov[1] = nir_src_comp_as_int(va->src[1].src, va->src[1].swizzle[0]);
            }
            if (ov[0] == 1 && ov[1] == 0)
               c->tex_kind = 4;            /* g_r_tex9 program 3: offset int2(1, 0): operand 3 #0x21e805, operands 4 / 5 #0, #1 */
            else {
               c->tex_kind = 0;
               return ps_gentex_scan(c);      /* not the template's shape: the general path (section 12) */
            }
         }
         break;
      default:
         c->tex_kind = 0;
         return ps_gentex_scan(c);      /* not the template's shape: the general path (section 12) */
      }
   }
   nir_alu_instr *v2 = coord && nir_def_instr(coord)->type == nir_instr_type_alu ? nir_instr_as_alu(nir_def_instr(coord)) : NULL;
   unsigned loc = 0;
   bool ok = v2 && v2->op == nir_op_vec2;
   for (unsigned k = 0; k < 2 && ok; k++) {
      nir_intrinsic_instr *ld = nir_src_as_intrinsic(v2->src[k].src);
      nir_intrinsic_instr *bc = ld && ld->intrinsic == nir_intrinsic_load_interpolated_input ? nir_src_as_intrinsic(ld->src[0]) : NULL;
      if (!ld || ld->intrinsic != nir_intrinsic_load_interpolated_input || nir_intrinsic_component(ld) != k ||
          nir_intrinsic_io_semantics(ld).location < VARYING_SLOT_VAR0 ||
          !bc || bc->intrinsic != nir_intrinsic_load_barycentric_pixel || nir_intrinsic_interp_mode(bc) == INTERP_MODE_NOPERSPECTIVE) {   /* the template interpolates its coordinate smooth */
         ok = false;
         break;
      }
      if (k == 0)
         loc = nir_intrinsic_io_semantics(ld).location;
      else if (nir_intrinsic_io_semantics(ld).location != loc)
         ok = false;
   }
   if (!ok) {
      c->tex_kind = 0;
      return ps_gentex_scan(c);      /* not the template's shape: the general path (section 12) */
   }
   c->tex_on = true;
   c->slot_base = AGX3_PS_TEX_COORD_SLOTS;
   c->tex_loc = loc;
   /* D.25: the registers the template's one sample names (pixel binding: set = space, binding = t / s register); the UMD gives the template the texture of that register */
   c->tex_reg1 = c->smp_reg1 = 0;
   for (unsigned k = 0; k < tex->num_srcs; k++) {
      nir_deref_instr *d = (tex->src[k].src_type == nir_tex_src_texture_deref || tex->src[k].src_type == nir_tex_src_sampler_deref) ? nir_src_as_deref(tex->src[k].src) : NULL;
      if (d && d->deref_type == nir_deref_type_var && d->var->data.descriptor_set == 0 && d->var->data.binding < 64) {
         if (tex->src[k].src_type == nir_tex_src_texture_deref) c->tex_reg1 = d->var->data.binding + 1;
         else c->smp_reg1 = d->var->data.binding + 1;
      }
   }
   for (unsigned k = 0; k < 4; k++) {
      c->tex_v[k] = agx3_new_vreg(c->f);
      pin_vreg(c, c->tex_v[k], k);
   }
   struct agx3_op ops[8];
   for (unsigned k = 0; k < 4; k++) {
      ops[2 * k] = OP_D(c->tex_v[k]);
      ops[2 * k + 1] = OP_I(0);
   }
   agx3_emit(c->f, 0, AGX3_ID_VFETCH, 8, ops);
   return true;
}

/* ---------------------------------------------------------------- s1a: fragment stage ---------------------------------------------------------------- */

static void frag_discard(struct ctx *c, nir_intrinsic_instr *in);
static void frag_intrinsic(struct ctx *c, nir_intrinsic_instr *in)
{
   switch (in->intrinsic) {
   case nir_intrinsic_load_barycentric_pixel:
      return;                                    /* consumed by load_interpolated_input */
   case nir_intrinsic_load_interpolated_input: {
      unsigned loc = nir_intrinsic_io_semantics(in).location, comp = nir_intrinsic_component(in);
      if (!nir_src_is_const(in->src[1]) || nir_src_as_uint(in->src[1]) != 0) {
         unsup(c, "load_interpolated_input with a non-zero or dynamic offset (arrays of varyings: no capture)");
         return;
      }
      if (c->tex_on && loc == c->tex_loc) {          /* only the texture coordinate reads it: the template stages it, nothing here uses the value */
         *valp(c, &in->def, 0) = (struct val){.k = VK_CONST, .v = 0};
         return;
      }
      for (unsigned k = 0; k < c->nslots; k++)
         if (c->slot_loc[k] == loc && c->slot_comp[k] == comp) {
            *valp(c, &in->def, 0) = (struct val){.k = VK_REG, .v = c->slot_vreg[k]};
            return;
         }
      unsup(c, "internal: interpolated input (location %u, component %u) has no slot", loc, comp);
      return;
   }
   case nir_intrinsic_load_pixel_coord:
      *valp(c, &in->def, 0) = (struct val){.k = VK_SR, .v = SR_TP_IN_GRID_X};
      *valp(c, &in->def, 1) = (struct val){.k = VK_SR, .v = SR_TP_IN_GRID_Y};
      return;
   case nir_intrinsic_store_output: {
      nir_io_semantics sem = nir_intrinsic_io_semantics(in);
      if (sem.location == FRAG_RESULT_DEPTH) {
         /* section 19: SV_Depth. The pipeline key says whether the depth output can reach a depth buffer (AGX3_PK_NO_DEPTH_OUT: no DSV, or depth test off: D3D then ignores it) */
         if (agx3_opts.no_depth_out)
            return;
         struct val v = *valp(c, in->src[0].ssa, 0);
         if (in->src[0].ssa->num_components != 1 || in->src[0].ssa->bit_size != 32 || v.k == VK_UNDEF || v.k == VK_NONE || v.b || v.k == VK_FF) {
            unsup(c, "a depth output that is not one defined 32-bit float");
            return;
         }
         c->fdepth_set = true;
         c->fdepth = v;
         return;
      }
      if (sem.location == FRAG_RESULT_SAMPLE_MASK && agx3_opts.smask)
         return;      /* MSAAFIX3: the constant was folded into the coverage frame's mask (smask_scan) */
      if (sem.location == FRAG_RESULT_STENCIL || sem.location == FRAG_RESULT_SAMPLE_MASK) {
         unsup(c, "fragment output %s (no oracle program of the stencil reference / sample-mask output is decoded)",
               sem.location == FRAG_RESULT_STENCIL ? "stencil reference" : "gl_SampleMask");
         return;
      }
      if (sem.location < FRAG_RESULT_DATA0 || sem.location > FRAG_RESULT_DATA7 || (sem.dual_source_blend_index && sem.location != FRAG_RESULT_DATA0)) {
         unsup(c, "fragment output location %u (render targets 0..7; dual-source blending is the second output of render target 0)", sem.location - FRAG_RESULT_DATA0);
         return;
      }
      unsigned tgt = sem.dual_source_blend_index ? 1 : sem.location - FRAG_RESULT_DATA0;   /* the dual-source output (src1) is kept in slot 1: only a blending pipeline that names a src1 factor takes it */
      unsigned comp = nir_intrinsic_component(in);
      if (comp > 3 || in->src[0].ssa->num_components != 1 || in->src[0].ssa->bit_size != 32) {
         unsup(c, "store_output of %u x %u bits at component %u", in->src[0].ssa->num_components, in->src[0].ssa->bit_size, comp);
         return;
      }
      struct val v = *valp(c, in->src[0].ssa, 0);
      if (v.k == VK_UNDEF) {
         unsup(c, "colour component %u of render target 0 is undefined (not written by the shader)", comp);
         return;
      }
      if (v.k == VK_NONE || v.b || v.k == VK_FF) {
         unsup(c, v.b || v.k == VK_FF ? "a boolean as colour" : "internal: output has no value");
         return;
      }
      c->fout[tgt][comp].set = true;
      c->fout[tgt][comp].v = v;
      c->ftmask |= 1u << tgt;
      return;
   }
   case nir_intrinsic_load_input: {
      /* flat varying: one ldcfr per component (r2_f_interp_flat, r_depth_out), the value is the THIRD register of the triple (VARYINGS.md 2.4) */
      unsigned loc = nir_intrinsic_io_semantics(in).location, comp0 = nir_intrinsic_component(in);
      if (!nir_src_is_const(in->src[0]) || nir_src_as_uint(in->src[0]) != 0 || in->def.bit_size != 32) {
         unsup(c, "flat varying with a non-zero / dynamic offset or not 32 bits wide");
         return;
      }
      for (unsigned n = 0; n < in->def.num_components; n++) {
         bool found = false;
         for (unsigned k = 0; k < c->nslots; k++)
            if (c->slot_loc[k] == loc && c->slot_comp[k] == comp0 + n) {
               *valp(c, &in->def, n) = (struct val){.k = VK_REG, .v = c->slot_vreg[k], .tup = 1, .comp = 2};
               found = true;
            }
         if (!found)
            unsup(c, "internal: flat input (location %u, component %u) has no slot", loc, comp0 + n);
      }
      return;
   }
   case nir_intrinsic_load_barycentric_centroid:
      if (c->frag && nir_intrinsic_interp_mode(in) != INTERP_MODE_NOPERSPECTIVE)
         return;          /* the interpolated input that uses it picks the centroid forms (mode 3) */
      unsup(c, "centroid noperspective interpolation (only centroid_perspective has a capture, g_r_cent_mix)");
      return;
   case nir_intrinsic_load_barycentric_sample:
   case nir_intrinsic_load_barycentric_at_sample:
   case nir_intrinsic_load_barycentric_at_offset:
      unsup(c, "centroid / sample / at-offset interpolation: captures exist (r2_f_interp_centroid, _sample) but their instruction forms are not tabled");
      return;
   case nir_intrinsic_load_front_face:
      /* no instruction here: the value is a marker; a b32csel of two proven codes on it becomes the captured icmp pair (frag_pack) */
      /* GG4SPEC C.1: any other use needs the value: op14981 T.L = SR_BACKFACE (0 = front), then the 32-bit select with the half condition (oracle ff_fs: op12320 d = (T.L == 0) ? a : b) gives the boolean (1 / 0) */
      /* the marker (byte parity with the captured fs_front) only for its exact shape: two b32csel uses, each selecting between two different float constants 0 / 1.0 */
      bool marker_only = true;
      unsigned nuse = 0;
      nir_foreach_use_including_if(use, &in->def) {
         nuse++;
         if (nir_src_is_if(use) || nir_src_use_instr(use)->type != nir_instr_type_alu || nir_instr_as_alu(nir_src_use_instr(use))->op != nir_op_b32csel || &nir_instr_as_alu(nir_src_use_instr(use))->src[0].src != use) {
            marker_only = false;
            continue;
         }
         nir_alu_instr *cs = nir_instr_as_alu(nir_src_use_instr(use));
         nir_const_value *a = nir_src_as_const_value(cs->src[1].src), *b2 = nir_src_as_const_value(cs->src[2].src);
         if (!a || !b2 || a[0].u32 == b2[0].u32 || (a[0].u32 != 0 && a[0].u32 != 0x3f800000u) || (b2[0].u32 != 0 && b2[0].u32 != 0x3f800000u))
            marker_only = false;
      }
      if (nuse != 2) marker_only = false;
      if (!marker_only) {
         unsigned T = agx3_new_vreg(c->f), one = mat_const(c, 1), zero = mat_const(c, 0), d = agx3_new_vreg(c->f);
         EMIT(c, 14981, OP_DL(T), OP_I(0), OP_SR(SR_BACKFACE), OP_I(0));
         EMIT(c, 12320, OP_D(d), OP_I(0), OP_I(0xc), OP_SL(T), OP_I(0), OP_I(0), OP_S(one), OP_I(0), OP_S(zero), OP_I(0));
         *valp(c, &in->def, 0) = (struct val){.k = VK_REG, .b = true, .v = d};
         return;
      }
      *valp(c, &in->def, 0) = (struct val){.k = VK_FF};
      return;
   case nir_intrinsic_ddx:
   case nir_intrinsic_ddx_fine:
   case nir_intrinsic_ddx_coarse:
   case nir_intrinsic_ddy:
   case nir_intrinsic_ddy_fine:
   case nir_intrinsic_ddy_coarse: {
      /* section 19 (oracle ddx_f / fw_f): dfdx = op1100, dfdy = op1132, one source each (`op1100 R0, #0x20, R0, #0x0`). Metal has one derivative; D3D's coarse may be computed as the fine one
       * (the functional spec allows a coarse derivative to be more accurate), so all three D3D forms take it. */
      bool x = in->intrinsic == nir_intrinsic_ddx || in->intrinsic == nir_intrinsic_ddx_fine || in->intrinsic == nir_intrinsic_ddx_coarse;
      if (in->def.bit_size != 32) {
         unsup(c, "a %u-bit derivative", in->def.bit_size);
         return;
      }
      for (unsigned k = 0; k < in->def.num_components; k++) {
         struct val v = *valp(c, in->src[0].ssa, k);
         unsigned r, d = agx3_new_vreg(c->f);
         if (v.b || v.k == VK_FF || v.k == VK_NONE || v.k == VK_UNDEF) {
            unsup(c, "a derivative of a boolean / undefined value");
            return;
         }
         gather(c, &v, 1, &r);
         if (c->failed)
            return;
         EMIT(c, x ? 1100 : 1132, OP_D(d), OP_I(0), OP_S(r), OP_I(0));
         *valp(c, &in->def, k) = (struct val){.k = VK_REG, .v = d};
      }
      return;
   }
   case nir_intrinsic_load_front_face_fsign:
      unsup(c, "load_front_face_fsign (a sign-valued front face: no captured shape)");
      return;
   case nir_intrinsic_demote_if:
   case nir_intrinsic_terminate_if:
      if (c->frag) {
         frag_discard(c, in);
         return;
      }
      unsup(c, "discard outside a pixel shader");
      return;
   case nir_intrinsic_demote:
   case nir_intrinsic_terminate:
      unsup(c, "discard / demote (the captured fs_discard builds the coverage with `copy` into a uniform register) %s", E21_1);
      return;
   case nir_intrinsic_load_frag_coord:
   case nir_intrinsic_load_frag_coord_z:
   case nir_intrinsic_load_frag_coord_w:
   case nir_intrinsic_load_frag_coord_w_rcp: {
      /* GG2SPEC B.4 (AGX3_GG_FRAGZW; oracle probes/tex fs_pos): gl_FragCoord.z = `op2559 R, #0x0, #1`, gl_FragCoord.w (= 1 / w_clip) = `op2559 R, #0x0, #0`: cf slots 1 and 0 of a pixel
       * program without varyings.  Apple shifts the varyings up by one slot when z is read (oracle f_zv fs_zv: z #1, uv #2 #3, d #4..#6) and the vertex shader would have to export z at
       * output 4: not modelled, so z is refused when the program interpolates anything.  Components x / y keep the old refusal (the pixel-coordinate form is the fs_pos alu pattern). */
      const bool single = in->intrinsic != nir_intrinsic_load_frag_coord;
      const unsigned zc = 2, wc = 3;
      nir_component_mask_t used = nir_def_components_read(&in->def);
      if (in->intrinsic == nir_intrinsic_load_frag_coord_w_rcp || (!single && (used & 3))) {
         unsup(c, "gl_FragCoord.z / .w and an unlowered frag coord (only .xy through the pixel coordinate has a capture, fs_pos)");
         return;
      }
      for (unsigned k = 0; k < in->def.num_components; k++) {
         unsigned comp = single ? (in->intrinsic == nir_intrinsic_load_frag_coord_z ? zc : wc) : k;
         if (!(used >> k & 1) && !single)
            continue;
         if (comp == zc && (c->nslots || c->slot_base)) {
            unsup(c, "gl_FragCoord.z in a pixel program with interpolated inputs (Apple shifts the varyings up by one slot and exports z from the vertex shader; oracle f_zv)");
            return;
         }
         unsigned d = agx3_new_vreg(c->f);
         EMIT(c, 2559, OP_D(d), OP_I(0), OP_I(comp == zc ? 1 : 0));
         *valp(c, &in->def, k) = (struct val){.k = VK_REG, .v = d};
      }
      return;
   }
   case nir_intrinsic_load_sample_id:
      if (c->msl && c->msl_open) {      /* MSLOOP4: the sample index is the loop counter */
         *valp(c, &in->def, 0) = (struct val){.k = VK_REG, .v = c->msl_cnt};
         return;
      }
      if (c->msl && list_is_empty(&in->def.uses))
         return;
      unsup(c, "fragment intrinsic load_sample_id");
      return;
   default:
      unsup(c, "fragment intrinsic %s", nir_intrinsic_infos[in->intrinsic].name);
      return;
   }
}

/* ---- fragment prologue (interpolation) and epilogue (pack to the render target format, pixel-order wait / store / release) ---- */
static int cmp_slot(const void *a, const void *b)
{
   const unsigned *x = a, *y = b;
   return x[0] != y[0] ? (x[0] < y[0] ? -1 : 1) : (x[1] < y[1] ? -1 : x[1] > y[1]);
}

/* slots: 1-based rank of (location, component) among the components the shader reads (every capture: col -> 1..4; r_fmt_r8 reads .x -> 1; rg16f -> 1, 2) */
static void frag_collect(struct ctx *c)
{
   unsigned lc[64][4], n = 0;
   nir_foreach_block(block, c->impl)
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic == nir_intrinsic_load_front_face)
            continue;        /* GG4SPEC C.1: every use has a lowering (marker select or a register value) */
         if (in->intrinsic == nir_intrinsic_load_front_face) {
            /* the front-face value is a marker, not a register: its only proven use is `gl_FrontFacing ? const : const` per colour component (a b32csel, source 0) */
            nir_foreach_use_including_if(use, &in->def) {
               if (nir_src_is_if(use) || nir_src_use_instr(use)->type != nir_instr_type_alu || nir_instr_as_alu(nir_src_use_instr(use))->op != nir_op_b32csel ||
                   &nir_instr_as_alu(nir_src_use_instr(use))->src[0].src != use) {
                  unsup(c, "gl_FrontFacing used as a condition of control flow or as data: only `gl_FrontFacing ? const : const` per colour component has a capture (fs_front)");
                  return;
               }
            }
            continue;
         }
         if (in->intrinsic != nir_intrinsic_load_interpolated_input && in->intrinsic != nir_intrinsic_load_input)
            continue;
         unsigned mode = 0;
         if (in->intrinsic == nir_intrinsic_load_input) {
            mode = 1;
         } else {
            nir_intrinsic_instr *bary = nir_src_as_intrinsic(in->src[0]);
            if (bary && bary->intrinsic == nir_intrinsic_load_barycentric_pixel && nir_intrinsic_interp_mode(bary) == INTERP_MODE_NOPERSPECTIVE)
               mode = 2;
            else if (bary && bary->intrinsic == nir_intrinsic_load_barycentric_centroid && nir_intrinsic_interp_mode(bary) != INTERP_MODE_NOPERSPECTIVE)
               mode = 3;
         }
         unsigned loc = nir_intrinsic_io_semantics(in).location, comp0 = nir_intrinsic_component(in);
         if (c->tex_on && loc == c->tex_loc && mode == 0)
            continue;
         for (unsigned nc = 0; nc < (mode == 1 ? in->def.num_components : 1u); nc++) {
         unsigned comp = comp0 + nc;
         if (loc < VARYING_SLOT_VAR0 || loc >= VARYING_SLOT_VAR0 + 32) {
            unsup(c, "fragment input at varying slot %u (only user varyings; gl_PointCoord, gl_Layer, gl_ViewportIndex ... have captures but no table rows)", loc);
            return;
         }
         bool have = false;
         for (unsigned k = 0; k < n; k++) {
            if (lc[k][0] == loc - VARYING_SLOT_VAR0 && lc[k][1] == comp) {
               have = true;
               if (lc[k][2] != mode) {
                  unsup(c, "one varying component read with two interpolation modes");
                  return;
               }
            }
         }
         if (!have) {
            if (n == 32) {
               unsup(c, "more than 32 interpolated components");
               return;
            }
            lc[n][0] = loc - VARYING_SLOT_VAR0;
            lc[n][2] = mode;
            lc[n][3] = 0;
            lc[n++][1] = comp;
         }
         }
      }
   if (agx3_opts.nocompact) {
      /* P9HANG.md round 12: Apple's interface (CAPTURE-DWM-DIFF.md (a)): every declared component of a location the program reads gets a slot (float4 = 4 slots, dead ones
       * included, as Apple's main0_in numbering), so the vertex program exports them all; a component the program does not read is not interpolated */
      unsigned nread = n;
      for (unsigned k = 0; k < nread; k++) {
         unsigned loc = lc[k][0], first = 0, ncomp = 4;
         bool seen = false;
         for (unsigned q = 0; q < k; q++)
            seen |= lc[q][0] == loc;
         if (seen)
            continue;
         nir_foreach_shader_in_variable(var, c->impl->function->shader) {
            if (var->data.location == (int)(loc + VARYING_SLOT_VAR0)) {
               first = var->data.location_frac;
               ncomp = glsl_get_components(glsl_without_array(var->type));
               break;
            }
         }
         for (unsigned comp = first; comp < first + ncomp && comp < 4; comp++) {
            bool have = false;
            for (unsigned q = 0; q < n; q++)
               have |= lc[q][0] == loc && lc[q][1] == comp;
            if (have)
               continue;
            if (n == 32) {
               unsup(c, "more than 32 interpolated components (AGX3C_NOCOMPACT)");
               return;
            }
            lc[n][0] = loc; lc[n][1] = comp; lc[n][2] = lc[k][2]; lc[n++][3] = 1;
         }
      }
   }
   qsort(lc, n, sizeof(lc[0]), cmp_slot);
   c->nslots = n;
   for (unsigned k = 0; k < n; k++) {
      c->slot_loc[k] = lc[k][0] + VARYING_SLOT_VAR0;
      c->slot_comp[k] = lc[k][1];
      c->slot_mode[k] = lc[k][2];
      c->slot_unread[k] = lc[k][3];
      for (unsigned q = 0; q < k; q++)
         if (c->slot_loc[q] == c->slot_loc[k] && c->slot_mode[q] != c->slot_mode[k]) {
            unsup(c, "one varying location with components of two interpolation modes");
            return;
         }
   }
   /* cf registers: W = cf0 when a smooth varying exists, then the smooth slots, the flat ones, the noperspective ones (each in slot order; the captured mix is smooth + flat) */
   unsigned nm[3] = {0, 0, 0};
   for (unsigned k = 0; k < n; k++)
      nm[c->slot_mode[k] == 3 ? 0 : c->slot_mode[k]]++;
   /* the texture template's coordinate (slots 1, 2) is a smooth varying even when the program reads no other one: W stays cf0, the coordinate cf1, cf2, and the flat / noperspective
    * registers follow it (oracle, D3D11-PATH.md D.17: textured + flat float4 reads ldcfr #3..#6, textured + noperspective float2 f32interp #3, #4) */
   if ((agx3_opts.gg_mask & AGX3_GG_FRAGW) && n) {
      nir_foreach_block(blk, c->impl)
         nir_foreach_instr(ins, blk) {
            if (ins->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *fi = nir_instr_as_intrinsic(ins);
            if (fi->intrinsic == nir_intrinsic_load_frag_coord_w || (fi->intrinsic == nir_intrinsic_load_frag_coord && (nir_def_components_read(&fi->def) & 8)))
               c->reads_w = true;
         }
   }
   bool smooth_any = nm[0] || c->slot_base || c->reads_w;
   unsigned start[3];
   start[0] = smooth_any ? 1 + c->slot_base : 0;
   start[1] = smooth_any ? 1 + c->slot_base + nm[0] : 0;
   start[2] = start[1] + nm[1];
   unsigned seen[3] = {0, 0, 0};
   for (unsigned k = 0; k < n; k++) {
      unsigned g = c->slot_mode[k] == 3 ? 0 : c->slot_mode[k];
      c->slot_cf[k] = start[g] + seen[g]++;
   }
}

static void frag_prologue(struct ctx *c)
{
   if (!c->nslots)
      return;
   unsigned w = 0, rcp = 0, sel = 0, rcpc = 0;
   bool smooth = false, cent = false;
   for (unsigned k = 0; k < c->nslots; k++) {
      smooth |= c->slot_mode[k] == 0;
      cent |= c->slot_mode[k] == 3;
   }
   if (cent) {
      /* g_r_cent_mix: coverage info -> sample selector (op12622), the clip W and every centroid interpolant at that sample */
      unsigned cv = agx3_new_vreg(c->f), wc = agx3_new_vreg(c->f);
      sel = agx3_new_vreg(c->f);
      rcpc = agx3_new_vreg(c->f);
      EMIT(c, 14981, OP_DL(cv), OP_I(0), OP_SR(SR_CVGINFO), OP_I(0));
      EMIT(c, 12622, OP_D(sel), OP_I(0), OP_SL(cv), OP_I(0));
      EMIT(c, 2549, OP_D(wc), OP_I(0), OP_I(0), OP_S(sel), OP_I(0));
      EMIT(c, 3664, OP_D(rcpc), OP_I(0), OP_S(wc), OP_I(0), OP_I(0));
   }
   if (smooth) {
      w = agx3_new_vreg(c->f);
      rcp = agx3_new_vreg(c->f);
      EMIT(c, 2550, OP_D(w), OP_I(0), OP_I(0));
      EMIT(c, 3664, OP_D(rcp), OP_I(0), OP_S(w), OP_I(0), OP_I(0));
   }
   for (unsigned k = 0; k < c->nslots; k++) {
      if (c->slot_unread[k])
         continue;
      unsigned cf = agx3_new_vreg(c->f), v;
      switch (c->slot_mode[k]) {
      case 0:
         v = agx3_new_vreg(c->f);
         EMIT(c, 2559, OP_D(cf), OP_I(0), OP_I(c->slot_cf[k]));
         EMIT(c, 3248, OP_D(v), OP_I(0), OP_S(cf), OP_I(0), OP_S(rcp), OP_I(0), OP_I(0), OP_I(c->slot_cf[k]));   /* blending: op3184 when the value is a saturated source (blend_saturate) */
         break;
      case 3:
         v = agx3_new_vreg(c->f);
         EMIT(c, 2558, OP_D(cf), OP_I(0), OP_I(c->slot_cf[k]), OP_S(sel), OP_I(0));
         EMIT(c, 3248, OP_D(v), OP_I(0), OP_S(cf), OP_I(0), OP_S(rcpc), OP_I(0), OP_I(0), OP_I(c->slot_cf[k]));
         break;
      case 2:       /* r2_f_interp_noperspective: the interpolant alone */
         v = cf;
         EMIT(c, 2559, OP_D(cf), OP_I(0), OP_I(c->slot_cf[k]));
         break;
      default: {    /* r2_f_interp_flat: ldcfr triple, value in the third register */
         unsigned q = new_tuple(c, 3);
         EMIT(c, 12704, OP_DT(q, 3), OP_I(0), OP_I(7), OP_I(c->slot_cf[k]));
         v = q;
         break;
      }
      }
      c->slot_vreg[k] = v;
   }
}

static int cmp_f(const void *a, const void *b)
{
   float x = *(const float *)a, y = *(const float *)b;
   return x < y ? -1 : x > y;
}

/* non-code constants as uniforms (--frag-consts=uniform): the distinct values in ascending order = the only capture (r2_f_layered: .2 .4 .9 -> U0 U1 U2) */
static void frag_collect_uniforms(struct ctx *c)
{
   for (unsigned kk = 0; kk < 32; kk++) {
      unsigned t = kk / 4, k = kk % 4;
      if (!c->fout[t][k].set || c->fout[t][k].v.k != VK_CONST || agx3_imm_code(c->fout[t][k].v.v) >= 0)
         continue;
      union { uint32_t u; float f; } cv = {.u = c->fout[t][k].v.v};
      bool have = false;
      for (unsigned q = 0; q < c->nucons; q++)
         have |= c->ucons[q] == cv.f || (cv.f != cv.f);
      if (cv.f != cv.f) {
         unsup(c, "a NaN colour constant");
         return;
      }
      if (!have) {
         if (c->nucons == 4) {
            unsup(c, "more than 4 uniform constants (the capture loads three words through a four-word load)");
            return;
         }
         c->ucons[c->nucons++] = cv.f;
      }
   }
   qsort(c->ucons, c->nucons, sizeof(float), cmp_f);
}

static int ucons_index(struct ctx *c, uint32_t bits)
{
   union { uint32_t u; float f; } cv = {.u = bits};
   for (unsigned q = 0; q < c->nucons; q++)
      if (c->ucons[q] == cv.f)
         return (int)q;
   return -1;
}

static void note_code(struct ctx *c, int code)
{
   for (unsigned q = 0; q < c->nucode; q++)
      if (c->ucode[q] == (unsigned)code)
         return;
   if (c->nucode < 8)
      c->ucode[c->nucode++] = code;
}

/* one packflt of a component pair into half `half` (1 = low, 2 = high) of register P, in two steps: frag_plan_pack makes every source available (ldimm of constants, the
 * front-face compares) and decides the form, frag_emit_pack writes the instruction. The two packs of a register P are emitted directly one after the other: the allocator's
 * liveness treats a write of a half register as a full definition, so P is "dead" between the two halves and nothing may be defined in between.
 *   (code, code)          op10256  (fs_min, fs_min2, fs_pos high half)
 *   (reg|U, reg|U)        op10246  (fs_vary, fs_layer low half)
 *   (reg|U, code), high   op10248  (fs_layer high half)
 *   (front-face select, front-face select), low   op10251 after the captured icmp pair (fs_front)
 * everything else (a code next to a register in another position / half): the code constant is first materialised by ldimm (general path, compute precedent only) */
struct packplan {
   unsigned id, half, mode;
   struct agx3_op src[2];
   int ca, cb;
};

static void frag_plan_pack(struct ctx *c, unsigned half, unsigned mode, struct val a, struct val b, struct packplan *pl)
{
   memset(pl, 0, sizeof *pl);
   pl->half = half;
   pl->mode = mode;
   if ((a.k == VK_FFSEL || b.k == VK_FFSEL) && !(half == 1 && a.k == VK_FFSEL && b.k == VK_FFSEL && mode == 4)) {
      /* GG4SPEC C.1: a front-face select outside the captured pairing is a value: op14981 T.L = SR_BACKFACE; op12320 d = (T.L == 0) ? first : second (the arms are the float 0 / 1.0 the marker was made for) */
      struct val *pv[2] = {&a, &b};
      for (unsigned q = 0; q < 2; q++) {
         if (pv[q]->k != VK_FFSEL)
            continue;
         unsigned ca = pv[q]->v >> 8, cb = pv[q]->v & 0xff, T = agx3_new_vreg(c->f), d = agx3_new_vreg(c->f);
         unsigned fa = mat_const(c, ca == (unsigned)agx3_imm_code(0) ? 0 : 0x3f800000u), fb = mat_const(c, cb == (unsigned)agx3_imm_code(0) ? 0 : 0x3f800000u);
         EMIT(c, 14981, OP_DL(T), OP_I(0), OP_SR(SR_BACKFACE), OP_I(0));
         EMIT(c, 12320, OP_D(d), OP_I(0), OP_I(0xc), OP_SL(T), OP_I(0), OP_I(0), OP_S(fa), OP_I(0), OP_S(fb), OP_I(0));
         *pv[q] = (struct val){.k = VK_REG, .v = d};
      }
   }
   if (a.k == VK_FFSEL || b.k == VK_FFSEL) {
      /* gl_FrontFacing ? green : red, per component the captured pair (fs_front, code/4af078dad9100bc9):
       *   op14981 T.L = SR_BACKFACE; op12416 T.H = (T.L == 0) ? codeA : codeB; op12416 T.L = (T.L == 0) ? codeA' : codeB'; op10251 P.L = pack(T.H, T.L)
       * (BACKFACE = 0 for a front face: the source says a front face selects the first arm; cc #0xc is the equal test of `isel` (op12290) too) */
      if (half != 1 || a.k != VK_FFSEL || b.k != VK_FFSEL || mode != 4) {
         unsup(c, "gl_FrontFacing select in this position / pairing (the capture has it for both components of the low pair, with constant arms)");
         return;
      }
      unsigned T = agx3_new_vreg(c->f);
      EMIT(c, 14981, OP_DL(T), OP_I(0), OP_SR(SR_BACKFACE), OP_I(0));
      EMIT(c, 12416, OP_DH(T), OP_I(0), OP_I(0xc), OP_SL(T), OP_I(0), OP_I(0), OP_I(a.v >> 8), OP_I(a.v & 0xff));
      EMIT(c, 12416, OP_DL(T), OP_I(0), OP_I(0xc), OP_SL(T), OP_I(0), OP_I(0), OP_I(b.v >> 8), OP_I(b.v & 0xff));
      note_code(c, a.v >> 8);
      note_code(c, a.v & 0xff);
      note_code(c, b.v >> 8);
      note_code(c, b.v & 0xff);
      pl->id = 10251;
      pl->src[0] = (struct agx3_op){.kind = OPK_SRC, .half = 2, .v = T};
      pl->src[1] = OP_SL(T);
      return;
   }
   /* the immediate codes (E21.2) are the unorm8 ones: another pack mode takes constants through registers */
   pl->ca = a.k == VK_CONST && mode == 4 ? agx3_imm_code(a.v) : -1;
   pl->cb = b.k == VK_CONST && mode == 4 ? agx3_imm_code(b.v) : -1;
   if (pl->ca >= 0 && pl->cb >= 0) {
      note_code(c, pl->ca);
      note_code(c, pl->cb);
      pl->id = 10256;
      return;
   }
   int cc[2] = {pl->ca, pl->cb};
   struct val v[2] = {a, b};
   bool code_ok = half == 2 && pl->cb >= 0 && pl->ca < 0;       /* the one captured mixed shape: register (or uniform) low, code high */
   for (unsigned q = 0; q < 2; q++) {
      if (v[q].k == VK_CONST && c->nucons && cc[q] < 0) {
         pl->src[q] = OP_U(ucons_index(c, v[q].v), 4);
      } else if (v[q].k == VK_CONST && cc[q] >= 0 && code_ok && q == 1) {
         pl->src[q] = OP_I(0);
      } else {
         unsigned r;
         gather(c, &v[q], 1, &r);
         pl->src[q] = OP_S(r);
      }
   }
   if (code_ok) {
      note_code(c, pl->cb);
      pl->id = 10248;
   } else
      pl->id = 10246;
}

static void frag_emit_pack(struct ctx *c, unsigned P, const struct packplan *pl)
{
   struct agx3_op d = pl->half == 1 ? OP_DL(P) : OP_DH(P);
   switch (pl->id) {
   case 10256:
      EMIT(c, 10256, d, OP_I(0), OP_I(pl->mode), OP_I(pl->ca), OP_I(pl->cb));
      break;
   case 10248:
      EMIT(c, 10248, d, OP_I(0), OP_I(pl->mode), pl->src[0], OP_I(0), OP_I(pl->cb));
      break;
   case 10251:
      EMIT(c, 10251, d, OP_I(0), OP_I(pl->mode), pl->src[0], OP_I(0), pl->src[1], OP_I(0));
      break;
   default:
      EMIT(c, 10246, d, OP_I(0), OP_I(pl->mode), pl->src[0], OP_I(0), pl->src[1], OP_I(0));
      break;
   }
}


/* ---------------------------------------------------------------- blending (BLEND.md) ----------------------------------------------------------------
 * The program of a blending pipeline = the corpus r_bl_* programs' shape: tile colour read at the start (frag_blend_prologue), the shader body, the arithmetic below on the four colour
 * components, then the usual packs and the store (frag_epilogue).  The formulas are the ones Apple's compiler emitted for the captured families, generalised over D3D12's factor and
 * operator set:
 *   ADD  both terms           fma(dst, Fd, src * Fs)           r_bl_alpha, r_bl_premul (Fs, Fd general); Fd = ONE: dst + src * Fs (r_bl_add); Fs = ONE: no multiply
 *   ADD  Fs = BLEND_FACTOR, Fd = 1 - BLEND_FACTOR:  fma(src - dst, U, dst)                     r_bl_const (the constant is a uniform operand of the fma)
 *   REV_SUBTRACT dst * Fd - src * Fs:  f32add with the negate modifier (0x2) on the second source   r_bl_revsub
 *   MIN / MAX                 fsel(src cc dst) with cc 3 / 7, the factors are ignored (D3D12)          r_bl_min, r_bl_max
 *   a term with factor ZERO is not computed; a destination channel nobody reads is not unpacked (the single unpack of b only, r_bl_alpha)
 * Two passes over the same code: `dry` collects which destination channels are read (they decide the unpack instructions), the second emits.  The colour the shader returns is NOT clamped
 * to [0, 1] before the factors (like Apple's code; D3D12 clamps for unorm targets: they differ only for out-of-range shader outputs). */
#define OP_SH(r) ((struct agx3_op){.kind = OPK_SRC, .half = 2, .v = (r)})

/* GG3B: the render target the blend code works on (0 = the key's `blend`, else blend_t[t]); the blend functions take no target argument */
static unsigned g_bt;
static const struct agx3_blend *cur_bl(void) { return g_bt ? &agx3_opts.blend_t[g_bt] : &agx3_opts.blend; }

struct bfac {
   int k;                 /* 0 value, 1 zero, 2 one, 3 uniform */
   struct val v;
   unsigned uni;
};

struct bst {
   bool dry, analysis;      /* analysis: the dry pass before the shader body exists (the output values are not known yet: only the channel needs are collected) */
   bool need_d[4];
   bool use_src1, use_bc;
   struct val d[4];
   struct val dummy;
   struct { bool have; struct bfac r; } cache[24][4];   /* factor values already computed (1 - sa is shared by the three colour channels, as in r_bl_alpha) */
};

static const char *bf_name(unsigned f)
{
   switch (f) {
   case AGX3_BF_ZERO: return "ZERO"; case AGX3_BF_ONE: return "ONE"; case AGX3_BF_SRC_COLOR: return "SRC_COLOR"; case AGX3_BF_INV_SRC_COLOR: return "INV_SRC_COLOR";
   case AGX3_BF_SRC_ALPHA: return "SRC_ALPHA"; case AGX3_BF_INV_SRC_ALPHA: return "INV_SRC_ALPHA"; case AGX3_BF_DEST_ALPHA: return "DEST_ALPHA";
   case AGX3_BF_INV_DEST_ALPHA: return "INV_DEST_ALPHA"; case AGX3_BF_DEST_COLOR: return "DEST_COLOR"; case AGX3_BF_INV_DEST_COLOR: return "INV_DEST_COLOR";
   case AGX3_BF_SRC_ALPHA_SAT: return "SRC_ALPHA_SAT"; case AGX3_BF_BLEND_FACTOR: return "BLEND_FACTOR"; case AGX3_BF_INV_BLEND_FACTOR: return "INV_BLEND_FACTOR";
   case AGX3_BF_SRC1_COLOR: return "SRC1_COLOR"; case AGX3_BF_INV_SRC1_COLOR: return "INV_SRC1_COLOR"; case AGX3_BF_SRC1_ALPHA: return "SRC1_ALPHA";
   case AGX3_BF_INV_SRC1_ALPHA: return "INV_SRC1_ALPHA"; case AGX3_BF_ALPHA_FACTOR: return "ALPHA_FACTOR"; case AGX3_BF_INV_ALPHA_FACTOR: return "INV_ALPHA_FACTOR";
   default: return "?";
   }
}

/* MSCOLOR5: the per-colour-group blend (frag_blend_ms) runs the channel arithmetic once per group, but Apple computes everything that does not read the destination once, in front of the first group
 * (oracle v_*_s4: op3248 / op3120 / op1028 of the source side are not repeated).  The arithmetic is deterministic, so the k-th blend operation of group g > 0 is the k-th of group 0: an operation
 * whose operands are all independent of the group's destination colour returns the value group 0 made; a dependent one is emitted again and its result is marked dependent. */
static struct {
   bool on;
   unsigned seq, ndep;
   bool have[512];
   struct val val[512];
   unsigned dep[1024];
} g_memo;

static bool bm_dep(struct val x)
{
   if (!g_memo.on || x.k != VK_REG)
      return false;
   for (unsigned i = 0; i < g_memo.ndep; i++)
      if (g_memo.dep[i] == x.v)
         return true;
   return false;
}

static void bm_mark(struct val x)
{
   if (x.k == VK_REG && g_memo.ndep < 1024)
      g_memo.dep[g_memo.ndep++] = x.v;
}

/* returns the slot of this operation; *hit = the value of an earlier group */
static unsigned bm_enter(bool dp, struct val *hit, bool *got)
{
   unsigned sq = g_memo.seq++;
   *got = false;
   if (!dp && sq < 512 && g_memo.have[sq]) {
      *hit = g_memo.val[sq];
      *got = true;
   }
   return sq;
}

static struct val bm_leave(unsigned sq, bool dp, struct val r)
{
   if (!g_memo.on)
      return r;
   if (dp)
      bm_mark(r);
   else if (sq < 512) {
      g_memo.have[sq] = true;
      g_memo.val[sq] = r;
   }
   return r;
}

#define BM_BEGIN(dpexpr)                                                                                  \
   unsigned _sq = 0;                                                                                      \
   bool _dp = false;                                                                                      \
   if (g_memo.on) {                                                                                       \
      struct val _hit;                                                                                    \
      bool _got;                                                                                          \
      _dp = (dpexpr);                                                                                     \
      _sq = bm_enter(_dp, &_hit, &_got);                                                                  \
      if (_got)                                                                                           \
         return _hit;                                                                                     \
   }

/* a source operand for a blend value: a component of an unpack pair is read in place (as Apple's code does), anything else goes through gather */
static struct agx3_op b_op(struct ctx *c, struct val v)
{
   if (v.k == VK_REG && v.tup)
      return OP_SO(v.v, v.comp);
   unsigned r;
   gather(c, &v, 1, &r);
   return OP_S(r);
}

static struct val b_reg(unsigned d) { return (struct val){.k = VK_REG, .v = d}; }

static struct val b_mul(struct ctx *c, struct bst *b, struct val x, struct val y)
{
   if (b->dry)
      return b->dummy;
   BM_BEGIN(bm_dep(x) || bm_dep(y))
   struct agx3_op ox = b_op(c, x), oy = b_op(c, y);
   unsigned d = agx3_new_vreg(c->f);
   EMIT(c, 3312, OP_D(d), OP_I(0), ox, OP_I(0), oy, OP_I(0));
   return bm_leave(_sq, _dp, b_reg(d));
}

/* x + y, with the negate modifier on y when `neg` (the second source: kernel `fsub`) */
static struct val b_add(struct ctx *c, struct bst *b, struct val x, struct val y, bool neg)
{
   if (b->dry)
      return b->dummy;
   BM_BEGIN(bm_dep(x) || bm_dep(y))
   struct agx3_op ox = b_op(c, x), oy = b_op(c, y);
   unsigned d = agx3_new_vreg(c->f);
   EMIT(c, 1020, OP_D(d), OP_I(0), ox, OP_I(0), oy, OP_I(neg ? 0x2 : 0));
   return bm_leave(_sq, _dp, b_reg(d));
}

static struct val b_fma(struct ctx *c, struct bst *b, struct val x, struct agx3_op uni, struct val y, struct val z)
{
   if (b->dry)
      return b->dummy;
   BM_BEGIN(bm_dep(x) || bm_dep(y) || bm_dep(z))
   struct agx3_op ox = b_op(c, x), oy = uni.kind == OPK_UNI ? uni : b_op(c, y), oz = b_op(c, z);
   unsigned d = agx3_new_vreg(c->f);
   EMIT(c, 2212, OP_D(d), OP_I(0), ox, OP_I(0), oy, OP_I(0), oz, OP_I(0));
   return bm_leave(_sq, _dp, b_reg(d));
}

/* 1 - x: op1028 with the immediate code of 1.0 (0x30) and the negate modifier (r_bl_alpha: `op1028 R5, #0x20, #0x30, R2, #0x22`); a constant folds */
static struct val b_one_minus(struct ctx *c, struct bst *b, struct val x)
{
   if (x.k == VK_CONST) {
      union { uint32_t u; float f; } cv = {.u = x.v};
      cv.f = 1.0f - cv.f;
      return (struct val){.k = VK_CONST, .v = cv.u};
   }
   if (b->dry)
      return b->dummy;
   BM_BEGIN(bm_dep(x))
   struct agx3_op ox = b_op(c, x);
   unsigned d = agx3_new_vreg(c->f);
   EMIT(c, 1028, OP_D(d), OP_I(0), OP_I(0x30), ox, OP_I(0x2));
   return bm_leave(_sq, _dp, b_reg(d));
}

static struct val b_minmax(struct ctx *c, struct bst *b, struct val x, struct val y, bool max)
{
   if (b->dry)
      return b->dummy;
   BM_BEGIN(bm_dep(x) || bm_dep(y))
   struct agx3_op ox = b_op(c, x), oy = b_op(c, y);
   unsigned d = agx3_new_vreg(c->f);
   EMIT(c, 10605, OP_D(d), OP_I(0), OP_I(max ? 7 : 3), ox, OP_I(0), oy, OP_I(0), ox, OP_I(0), oy, OP_I(0));
   return bm_leave(_sq, _dp, b_reg(d));
}

static struct val b_dst(struct bst *b, unsigned ch)
{
   b->need_d[ch] = true;
   return b->d[ch];
}

static struct val b_src1(struct ctx *c, struct bst *b, unsigned ch)
{
   b->use_src1 = true;
   if (g_bt || agx3_opts.mrt_blend) {
      unsup(c, "blend factor SRC1_*: dual-source blending needs the second output of render target 0 (SV_Target1), not several render targets");
      return b->dummy;
   }
   if (!b->analysis && !c->fout[1][ch].set) {
      unsup(c, "blend factor SRC1_*: the pixel shader does not write the second output (SV_Target1) component %u", ch);
      return b->dummy;
   }
   return c->fout[1][ch].v;
}

/* the factor of one channel: *zero / *one for the constants, else *v (a value) or *uni (a blend constant uniform number, `u`) */
static struct bfac b_factor_raw(struct ctx *c, struct bst *b, unsigned f, unsigned ch)
{
   struct bfac r = {0};
   bool al = ch == 3;
   struct val s3 = c->fout[g_bt][3].v;
   if (al) {                                 /* D3D12 uses the alpha forms for the alpha equation: the colour factors name the alpha component */
      switch (f) {
      case AGX3_BF_SRC_COLOR: f = AGX3_BF_SRC_ALPHA; break;
      case AGX3_BF_INV_SRC_COLOR: f = AGX3_BF_INV_SRC_ALPHA; break;
      case AGX3_BF_DEST_COLOR: f = AGX3_BF_DEST_ALPHA; break;
      case AGX3_BF_INV_DEST_COLOR: f = AGX3_BF_INV_DEST_ALPHA; break;
      case AGX3_BF_SRC1_COLOR: f = AGX3_BF_SRC1_ALPHA; break;
      case AGX3_BF_INV_SRC1_COLOR: f = AGX3_BF_INV_SRC1_ALPHA; break;
      default: break;
      }
   }
   switch (f) {
   case AGX3_BF_ZERO: r.k = 1; break;
   case AGX3_BF_ONE: r.k = 2; break;
   case AGX3_BF_SRC_COLOR: r.v = c->fout[g_bt][ch].v; break;
   case AGX3_BF_INV_SRC_COLOR: r.v = b_one_minus(c, b, c->fout[g_bt][ch].v); break;
   case AGX3_BF_SRC_ALPHA: r.v = s3; break;
   case AGX3_BF_INV_SRC_ALPHA: r.v = b_one_minus(c, b, s3); break;
   case AGX3_BF_DEST_ALPHA: r.v = b_dst(b, 3); break;
   case AGX3_BF_INV_DEST_ALPHA: r.v = b_one_minus(c, b, b_dst(b, 3)); break;
   case AGX3_BF_DEST_COLOR: r.v = b_dst(b, ch); break;
   case AGX3_BF_INV_DEST_COLOR: r.v = b_one_minus(c, b, b_dst(b, ch)); break;
   case AGX3_BF_SRC_ALPHA_SAT:
      if (al) {
         r.k = 2;
      } else {
         struct val inv = b_one_minus(c, b, b_dst(b, 3));
         r.v = b_minmax(c, b, s3, inv, false);
      }
      break;
   case AGX3_BF_BLEND_FACTOR:
   case AGX3_BF_ALPHA_FACTOR:
      b->use_bc = true;
      r.k = 3;
      r.uni = f == AGX3_BF_ALPHA_FACTOR || al ? AGX3_PS_UNI_BLEND_A : AGX3_PS_UNI_BLEND_R + ch;
      break;
   case AGX3_BF_INV_BLEND_FACTOR:
   case AGX3_BF_INV_ALPHA_FACTOR: {
      b->use_bc = true;
      unsigned u = f == AGX3_BF_INV_ALPHA_FACTOR || al ? AGX3_PS_UNI_BLEND_A : AGX3_PS_UNI_BLEND_R + ch;
      struct val uv = {.k = VK_DP, .v = u};
      r.v = b->dummy;
      if (!b->dry) {
         unsigned reg;
         struct val h;
         bool got = false;
         unsigned sq = g_memo.on ? bm_enter(false, &h, &got) : 0;
         if (got)
            reg = h.v;
         else {
            gather(c, &uv, 1, &reg);
            bm_leave(sq, false, b_reg(reg));
         }
         r.v = b_one_minus(c, b, b_reg(reg));
      }
      break;
   }
   case AGX3_BF_SRC1_COLOR: r.v = b_src1(c, b, ch); break;
   case AGX3_BF_INV_SRC1_COLOR: r.v = b_one_minus(c, b, b_src1(c, b, ch)); break;
   case AGX3_BF_SRC1_ALPHA: r.v = b_src1(c, b, 3); break;
   case AGX3_BF_INV_SRC1_ALPHA: r.v = b_one_minus(c, b, b_src1(c, b, 3)); break;
   default:
      unsup(c, "blend factor %u", f);
      break;
   }
   return r;
}

static struct bfac b_factor(struct ctx *c, struct bst *b, unsigned f, unsigned ch)
{
   bool chan = f == AGX3_BF_SRC_COLOR || f == AGX3_BF_INV_SRC_COLOR || f == AGX3_BF_DEST_COLOR || f == AGX3_BF_INV_DEST_COLOR || f == AGX3_BF_SRC1_COLOR || f == AGX3_BF_INV_SRC1_COLOR ||
               f == AGX3_BF_BLEND_FACTOR || f == AGX3_BF_INV_BLEND_FACTOR;
   unsigned slot = chan ? ch : 0;
   if (f >= 24)
      return b_factor_raw(c, b, f, ch);
   if (f == AGX3_BF_SRC_ALPHA_SAT && ch == 3)      /* the alpha equation: constant one */
      slot = 3;
   if (!b->cache[f][slot].have) {
      b->cache[f][slot].r = b_factor_raw(c, b, f, ch);
      b->cache[f][slot].have = true;
   }
   return b->cache[f][slot].r;
}

/* x * F: x itself for F = ONE (the caller handles ZERO) */
static struct val b_term(struct ctx *c, struct bst *b, struct val x, struct bfac f)
{
   if (f.k == 2)
      return x;
   if (f.k == 3) {
      struct val uv = {.k = VK_DP, .v = f.uni};
      unsigned reg = 0;
      if (!b->dry) {
         struct val h;
         bool got = false;
         unsigned sq = g_memo.on ? bm_enter(false, &h, &got) : 0;
         if (got)
            reg = h.v;
         else {
            gather(c, &uv, 1, &reg);
            bm_leave(sq, false, b_reg(reg));
         }
      }
      return b_mul(c, b, x, b_reg(reg));
   }
   return b_mul(c, b, x, f.v);
}

static struct val b_zero(void) { return (struct val){.k = VK_CONST, .v = 0}; }

static struct val b_channel(struct ctx *c, struct bst *b, unsigned ch)
{
   const struct agx3_blend *bl = cur_bl();
   bool al = ch == 3;
   unsigned op = al ? bl->op_alpha : bl->op, sf = al ? bl->src_alpha : bl->src, df = al ? bl->dst_alpha : bl->dst;
   struct val s = c->fout[g_bt][ch].v;
   if (op == AGX3_BO_MIN || op == AGX3_BO_MAX)
      return b_minmax(c, b, s, b_dst(b, ch), op == AGX3_BO_MAX);
   if (op == AGX3_BO_ADD && sf == AGX3_BF_BLEND_FACTOR && df == AGX3_BF_INV_BLEND_FACTOR && !al) {      /* r_bl_const: lerp, the constant is the multiplier operand of the fma */
      b->use_bc = true;
      struct val d = b_dst(b, ch);
      struct val diff = b_add(c, b, s, d, true);
      return b_fma(c, b, diff, OP_U(AGX3_PS_UNI_BLEND_R + ch, 4), b->dummy, d);
   }
   struct bfac fs = b_factor(c, b, sf, ch), fd = b_factor(c, b, df, ch);
   if (c->failed)
      return b->dummy;
   bool sn = fs.k == 1, dn = fd.k == 1;
   if (sn && dn)
      return b_zero();
   struct val ts = sn ? b->dummy : b_term(c, b, s, fs);
   if (op == AGX3_BO_ADD) {
      if (dn)
         return ts;
      struct val d = b_dst(b, ch);
      if (sn)
         return b_term(c, b, d, fd);
      if (fd.k == 2)
         return b_add(c, b, d, ts, false);                           /* r_bl_add: dst + src */
      if (fd.k == 0)
         return b_fma(c, b, d, (struct agx3_op){0}, fd.v, ts);        /* r_bl_alpha / r_bl_premul: fma(dst, Fd, src * Fs) */
      return b_add(c, b, b_term(c, b, d, fd), ts, false);
   }
   /* SUBTRACT = src term - dst term, REV_SUBTRACT = dst term - src term (r_bl_revsub: `f32add dst, src #0x12`) */
   struct val td = dn ? b->dummy : b_term(c, b, b_dst(b, ch), fd);
   if (op == AGX3_BO_SUBTRACT) {
      if (dn)
         return ts;
      return b_add(c, b, sn ? b_zero() : ts, td, true);
   }
   if (sn)
      return td;
   return b_add(c, b, dn ? b_zero() : td, ts, true);
}

/* the colour write mask that matters for the target: 0 = every channel of the format (a mask that covers the r8 / rg8 channels is a full mask), else the D3D bits (r 1, g 2, b 4, a 8) */
static unsigned partial_wmask(const struct agx3_rtfmt *fmt)
{
   unsigned wm = cur_bl()->write_mask & 0xf, all = fmt && fmt->ncomp < 4 ? (1u << fmt->ncomp) - 1 : 0xf;
   return !wm || (wm & all) == all ? 0 : wm;
}

/* a channel the blend computes: every channel, or only the written ones of a partial mask (oracle bl_premul_rgb / bl_premul_a: Apple blends only the channels it stores) */
static bool blend_ch_on(const struct agx3_rtfmt *fmt, unsigned k)
{
   unsigned wm = partial_wmask(fmt);
   return !wm || (wm >> k & 1);
}

/* checks of the key against what has a capture; the reason or NULL */
static bool blend_srgb_fmt(const struct agx3_rtfmt *fmt) { return !strcmp(fmt->name, "rgba8_srgb") || !strcmp(fmt->name, "bgra8_srgb"); }
/* BLENDSRGB (BLENDFMT-DECODE, g13 g13_bl_*_{rgba,bgra}8srgb): the blend of an sRGB 8-bit target = the unorm program with the tile unpack modes #0x10 (r, g) / #0x11 (b, a); the epilogue pack is the store's */
static unsigned blend_unpack_mode(const struct agx3_rtfmt *fmt, bool high) { return blend_srgb_fmt(fmt) ? (high ? 0x11 : 0x10) : 4; }

static const char *blend_refusal(struct ctx *c, const struct agx3_rtfmt *fmt, bool mrt)
{
   const struct agx3_blend *bl = cur_bl();
   const bool srgb_ok = blend_srgb_fmt(fmt) && !mrt && !agx3_opts.ms && !agx3_opts.rt_alpha && !partial_wmask(fmt);
   if (!srgb_ok && strcmp(fmt->name, "rgba8_unorm") && strcmp(fmt->name, "bgra8_unorm") && strcmp(fmt->name, "r8_unorm") && strcmp(fmt->name, "rg8_unorm") && strcmp(fmt->name, "rgba16_float"))
      return "blending needs a render target of rgba8 / bgra8 / r8 / rg8 unorm or rgba16 float (section 19 oracle bl_*; srgb / snorm / 32-bit targets have no oracle program)";
   if (partial_wmask(fmt) && fmt->ncomp != 4)
      return "blending together with a partial colour write mask on an r8 / rg8 / A8 target (the oracle form is for 4-channel unorm targets)";
   if (agx3_opts.frag_tail && !agx3_opts.frag_texture)
      return "blending together with discard (no capture: the coverage frame and the tile read have no common program)";
   if (bl->op < AGX3_BO_ADD || bl->op > AGX3_BO_MAX || bl->op_alpha < AGX3_BO_ADD || bl->op_alpha > AGX3_BO_MAX)
      return "blend operation outside ADD..MAX";
   return NULL;
}

/* the tile load: pixwait #2 #0x8; lldcol.  Without a texture it is the start of the program and lldcol carries the 0x40 "first instruction" flag (r_bl_*); behind a sample the sample
 * has it (oracle texk_alpha / texk_premul, D3D11-PATH D.7: `smp ... #0x201100040` then `pixwait #2 #8; lldcol R, #0x2000800000`) */
/* section 19 (oracle bl_R8Unorm / bl_RG8Unorm / bl_RGBA16Float): r8 / rg8 read the tile into a half with op12991 (mask #0x10 / #0x30), rgba16f into a pair with op13015 (mask #0xf1) */
static unsigned blend_nch(const struct agx3_rtfmt *fmt) { return fmt->ncomp; }
static bool blend_float(const struct agx3_rtfmt *fmt) { return !strcmp(fmt->name, "rgba16_float"); }
/* GG3B: the load of target t's tile bytes: `wait` = the pixwait #2 mask in front of it (0 = none: the wait group was waited by an earlier load), `off` = the tile offset of the target (the selector
 * operand: oracle m2_b1_alpha / m3_b012_alpha: 4, 8), `first` = the first lldcol of the program (only it carries the 0x40 base flag) */
static void frag_blend_tile_load_t(struct ctx *c, const struct agx3_rtfmt *fmt, unsigned wait, unsigned off, bool first, unsigned P)
{
   unsigned id = fmt->ncomp == 4 && !blend_float(fmt) ? 12999 : blend_float(fmt) ? 13015 : 12991;
   struct agx3_op d = id == 12999 ? OP_D(P) : id == 13015 ? OP_DT(P, 2) : OP_DL(P);
   struct agx3_op o[] = {d, OP_I(0), OP_I(fmt->lstcol_mask), OP_I(off), OP_I(1), OP_I(0), OP_I(0), OP_I(0)};
   if (wait)
      EMIT(c, 14764, OP_I(0), OP_I(2), OP_I(wait));
   struct agx3_instr *i = emit_ops(c, id, o, ARRAY_LEN(o));
   if (c->tex_on || c->ps_gentex || !first)
      i->ops[agx3_flags_index(i)].imm &= ~(uint64_t)0x40;
}

static void frag_blend_tile_load(struct ctx *c, const struct agx3_rtfmt *fmt)
{
   frag_blend_tile_load_t(c, fmt, 0x8, 0, true, c->blend_P);
}

/* the start of a blending program: pixwait #1 #0x200; pixwait #2 #0x8; lldcol (r_bl_*, the first three instructions of all of them).  An equation that reads no destination channel (src ONE / dst ZERO
 * and the like) needs no tile read: the program is the plain one with the factor arithmetic. */
static void frag_blend_prologue(struct ctx *c, const struct agx3_rtfmt *fmt)
{
   const char *why = blend_refusal(c, fmt, false);
   if (why) {
      unsup(c, "%s", why);
      return;
   }
   c->blend_on = true;
   struct bst b;
   memset(&b, 0, sizeof b);
   b.dummy = b_reg(0);
   b.dry = b.analysis = true;
   for (unsigned k = 0; k < blend_nch(fmt) && !c->failed; k++)
      if (blend_ch_on(fmt, k))
         (void)b_channel(c, &b, k);
   if (c->failed)
      return;
   c->blend_const = b.use_bc;
   bool need = false;
   for (unsigned k = 0; k < 4; k++)
      need |= b.need_d[k] && (k < blend_nch(fmt) || fmt->ncomp == 4 || (k == 3 && agx3_opts.rt_alpha));      /* r8 / rg8: a destination alpha (or b) the target lacks is a constant, no tile read; A8: alpha is the channel */
   if (!need)
      return;
   c->blend_tile = true;
   c->blend_P = blend_float(fmt) ? new_tuple(c, 2) : agx3_new_vreg(c->f);
   if (c->ps_gentex)          /* general texture path: the samples are in the body; the tile load goes behind them (frag_blend_apply) */
      return;
   if (!c->tex_on) {
      c->blend_head = true;
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
   }
   if (agx3_opts.ms && (agx3_opts.gg_mask & AGX3_GG_BLENDAPL))
      return;                  /* MSCOLOR5: the tile is read per colour group (frag_blend_ms), not at the start */
   frag_blend_tile_load(c, fmt);
}

/* ---------------------------------------------------------------- GG3B: blending / write masks of several render targets ----------------------------------------------------------------
 * Oracle (probes ./scratch/gg3b/probes m2_* m3_* m4_*, rows capg_rows_gg3b.tsv): a blended target reads its own tile bytes with `lldcol` (the selector operand = the tile offset of the target) behind its own
 * pixwait group; the loads of all blended targets are issued highest target first at the start of the program, right behind `pixwait #1 #0x200`; the first lldcol alone carries the 0x40 base flag.
 * The wait bit of a load is the group's: target 0 and every target >= 3 share 0x8, target 1 0x20, target 2 0x80 (a load whose bit was waited earlier has no pixwait of its own).  A store then waits
 * only for the rest of its group (0xc -> 0x4, 0x30 -> 0x10, 0xc0 -> 0x40).  Each target's store form is the one of a single target of its format with the target's own write mask (lstcol mask operand =
 * the D3D mask << 4, the half store 13963 for one or two channels, 13971 for three).  Apple gives the loads the tokens 8, 1, 2, 3 (we use token 8 for all: a wait for it waits all of them). */
static unsigned mrt_load_bit(unsigned d) { return d == 1 ? 0x20u : d == 2 ? 0x80u : 0x8u; }

/* the tile offsets (selector operands) and dense indices of the key's bound targets */
static void mrt_layout(unsigned off[8], unsigned dense[8])
{
   unsigned end = 0, n = 0;
   for (unsigned t = 0; t < 8; t++) {
      const struct agx3_rtfmt *f = agx3_opts.rt_fmt_t[t] ? agx3_rtfmt_find(agx3_opts.rt_fmt_t[t]) : NULL;
      off[t] = dense[t] = 0;
      if (!f)
         continue;
      unsigned al = agx3_rtfmt_align(f);
      off[t] = (end + al - 1) & ~(al - 1);
      end = off[t] + agx3_rtfmt_bytes(f);
      dense[t] = n++;
   }
}

static bool mrt_blends(unsigned t)
{
   return (t ? &agx3_opts.blend_t[t] : &agx3_opts.blend)->enable;
}

static void frag_blend_prologue_mrt(struct ctx *c)
{
   unsigned off[8], dense[8];
   bool any = false;
   mrt_layout(off, dense);
   c->blend_on = true;
   for (unsigned t = 0; t < 8 && !c->failed; t++) {
      const struct agx3_rtfmt *fmt = agx3_opts.rt_fmt_t[t] ? agx3_rtfmt_find(agx3_opts.rt_fmt_t[t]) : NULL;
      if (!fmt || !mrt_blends(t))
         continue;
      g_bt = t;
      const char *why = blend_refusal(c, fmt, true);
      if (why) {
         unsup(c, "render target %u: %s", t, why);
         break;
      }
      struct bst b;
      memset(&b, 0, sizeof b);
      b.dummy = b_reg(0);
      b.dry = b.analysis = true;
      for (unsigned k = 0; k < blend_nch(fmt) && !c->failed; k++)
         if (blend_ch_on(fmt, k))
            (void)b_channel(c, &b, k);
      if (c->failed)
         break;
      c->blend_const |= b.use_bc;
      bool need = false;
      for (unsigned k = 0; k < 4; k++)
         need |= b.need_d[k] && (k < blend_nch(fmt) || fmt->ncomp == 4);
      if (need) {
         c->mb[t].tile = true;
         c->mb[t].P = blend_float(fmt) ? new_tuple(c, 2) : agx3_new_vreg(c->f);
         any = true;
      }
   }
   g_bt = 0;
   if (c->failed || !any)
      return;
   if (c->tex_on || c->ps_gentex || agx3_opts.frag_tail) {
      unsup(c, "blending of several render targets together with a texture sample or discard (no oracle program of the two frames together)");
      return;
   }
   c->blend_tile = true;
   c->blend_head = true;
   EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
   bool first = true;
   for (unsigned t = 8; t-- > 0;)
      if (c->mb[t].tile) {
         const struct agx3_rtfmt *fmt = agx3_rtfmt_find(agx3_opts.rt_fmt_t[t]);
         unsigned bit = mrt_load_bit(dense[t]);
         frag_blend_tile_load_t(c, fmt, c->mb_waited & bit ? 0 : bit, off[t], first, c->mb[t].P);
         c->mb_waited |= bit;
         first = false;
      }
}

/* D3D12 / Metal clamp the source colour of a unorm target to [0, 1] before the blend.  Apple's code does it in the producer where it can: the interpolation multiply op3248 becomes
 * its saturating 12-byte form op3184 (the oracle: `saturate(in.col)` without blending = op3184, and every r_bl_* program), f32setexp op3320 becomes op3128 (oracle texk_alpha:
 * `t.a * 0.5`), anything else gets the saturating move op926 `R, #0x20, Rs, #0x10, #0x80` (oracle texsat / texk_*: the three colour channels of a sample).  Here every source gets
 * the op926 (a constant is clamped at compile time); the peephole fold_sat (agx3_peep.c) folds it into a single-use producer of those two forms. */
static void blend_saturate(struct ctx *c, struct val *v)
{
   if (v->k == VK_CONST) {
      float f;
      memcpy(&f, &v->v, 4);
      f = f > 1.0f ? 1.0f : f >= 0.0f ? f : 0.0f;       /* NaN -> 0 */
      memcpy(&v->v, &f, 4);
      return;
   }
   if (v->k == VK_FF || v->k == VK_FFSEL || v->b) {
      unsup(c, "a boolean / front-facing marker as a blended colour component");
      return;
   }
   unsigned src = 0, t = agx3_new_vreg(c->f);
   gather(c, v, 1, &src);
   EMIT(c, 926, OP_D(t), OP_I(0), OP_S(src), OP_I(0), OP_I(0x80));
   *v = (struct val){.k = VK_REG, .v = t};
}

/* the four blended colour components replace c->fout[t][0..3] */
static void frag_blend_apply_t(struct ctx *c, const struct agx3_rtfmt *fmt, unsigned t)
{
   struct bst b;
   struct val out[4];
   memset(&b, 0, sizeof b);
   b.dummy = b_reg(0);
   for (unsigned k = 0; k < 4; k++)
      if (!c->fout[t][k].set) {
         unsup(c, "colour component %u of render target %u is not written by the shader (the blend reads it)", k, t);
         return;
      }
   if (c->f->ps_discard) {
      unsup(c, "blending together with discard (no capture)");
      return;
   }
   g_bt = t;
   const unsigned nch = blend_nch(fmt);
   if (t == 0 && c->blend_tile && c->ps_gentex)
      frag_blend_tile_load(c, fmt);
   for (unsigned k = 0; k < 4 && !c->failed && !blend_float(fmt); k++)      /* a float target blends the unclamped source (D3D: clamping is for unorm targets) */
      blend_saturate(c, &c->fout[t][k].v);
   b.dry = true;
   for (unsigned k = 0; k < nch && !c->failed; k++)
      if (blend_ch_on(fmt, k))
         (void)b_channel(c, &b, k);
   if (c->failed)
      return;
   if (b.use_bc && agx3_opts.frag_uniform_consts) {
      unsup(c, "blend constants together with --frag-consts=uniform (both want the pixel uniform window)");
      return;
   }
   b.dry = false;
   memset(b.cache, 0, sizeof b.cache);
   unsigned P = t ? c->mb[t].P : c->blend_P;
   if (blend_float(fmt)) {
      /* rgba16f: the four f16 halves of the tile pair -> f32 with op1026 (the f16 -> f32 conversion of isel_half; Apple reads the halves directly as op2216 sources) */
      for (unsigned k = 0; k < 4; k++)
         if (b.need_d[k]) {
            unsigned t = agx3_new_vreg(c->f);
            EMIT(c, 1026, OP_D(t), OP_I(0), ((struct agx3_op){.kind = OPK_SRC, .half = (uint8_t)(1 + (k & 1)), .off = (uint8_t)(k >> 1), .v = P}), OP_I(0), OP_I(0x80));
            b.d[k] = (struct val){.k = VK_REG, .v = t};
         }
   } else if (nch < 4) {
      /* r8: op14432 of the low half (the single unpack, oracle bl_R8Unorm); rg8: op14433 of the low half -> r, g; a missing g / b reads 0, alpha 1 (D3D's default of a missing channel) */
      if (nch == 1 && (b.need_d[0] || (agx3_opts.rt_alpha && b.need_d[3]))) {
         unsigned t = agx3_new_vreg(c->f);
         EMIT(c, 14432, OP_D(t), OP_I(0), OP_I(4), OP_SL(P), OP_I(0));
         b.d[0] = (struct val){.k = VK_REG, .v = t};
      } else if (nch == 2 && (b.need_d[0] || b.need_d[1])) {
         unsigned t = new_tuple(c, 2);
         EMIT(c, 14433, OP_DT(t, 2), OP_I(0), OP_I(4), OP_SL(P), OP_I(0));
         b.d[0] = (struct val){.k = VK_REG, .v = t, .tup = 1, .comp = 0};
         b.d[1] = (struct val){.k = VK_REG, .v = t, .tup = 1, .comp = 1};
      }
      for (unsigned k = nch; k < 4; k++)
         b.d[k] = (struct val){.k = VK_CONST, .v = k == 3 ? 0x3f800000u : 0u};
      if (agx3_opts.rt_alpha)
         b.d[3] = b.d[0];                 /* A8: the destination alpha is the stored channel */
   } else {
   /* unpack the destination channels that are read: low half = r, g (one pair), high half = b, a (the single form when only b is read, r_bl_alpha / r_bl_premul / r_bl_mult) */
   if (b.need_d[0] || b.need_d[1]) {
      unsigned t = new_tuple(c, 2);
      EMIT(c, 14433, OP_DT(t, 2), OP_I(0), OP_I(blend_unpack_mode(fmt, false)), OP_SL(P), OP_I(0));
      b.d[0] = (struct val){.k = VK_REG, .v = t, .tup = 1, .comp = 0};
      b.d[1] = (struct val){.k = VK_REG, .v = t, .tup = 1, .comp = 1};
   }
   if (b.need_d[3] || (b.need_d[2] && blend_srgb_fmt(fmt))) {      /* sRGB: no single-unpack capture, b alone also takes the pair form */
      unsigned t = new_tuple(c, 2);
      EMIT(c, 14433, OP_DT(t, 2), OP_I(0), OP_I(blend_unpack_mode(fmt, true)), OP_SH(P), OP_I(0));
      b.d[2] = (struct val){.k = VK_REG, .v = t, .tup = 1, .comp = 0};
      b.d[3] = (struct val){.k = VK_REG, .v = t, .tup = 1, .comp = 1};
   } else if (b.need_d[2]) {
      unsigned t = agx3_new_vreg(c->f);
      EMIT(c, 14432, OP_D(t), OP_I(0), OP_I(4), OP_SH(P), OP_I(0));
      b.d[2] = (struct val){.k = VK_REG, .v = t};
   }
   }
   for (unsigned k = 0; k < nch && !c->failed; k++)
      if (blend_ch_on(fmt, k))
         out[k] = b_channel(c, &b, k);
   if (c->failed)
      return;
   for (unsigned k = 0; k < nch; k++)
      if (blend_ch_on(fmt, k))
         c->fout[t][k].v = out[k];
}
static void frag_blend_apply(struct ctx *c)
{
   frag_blend_apply_t(c, agx3_rtfmt_find(agx3_opts.rt_format), 0);
   g_bt = 0;
}


/* ---------------------------------------------------------------- MSCOLOR5: Apple's 4x blend that reads the destination (bit 49 BLENDAPL, MSCOLOR4.md / MSCOLOR5.md) ----------------------------------------------------------------
 * Oracle v_{alpha,add,pre,sub,rsub,min,max,mul,bc,sat,inv,dstc}_s4 (tests/data/mscolor4/oracle).  The coverage word (rld SR_CVGINFO) is split by op14753 into four halves; each half holds the sample masks of two
 * colour groups (byte 0: op454 x & 0xff, byte 1: op17195 x >> 8).  Eight groups, unrolled.  Group g: read the tile colour of the samples of its mask (op13001, the mask as selector), compute the mask of group g + 1
 * and FLAG0 = (it is not 0), unpack, the destination stage of the 1x blend, then
 *    copy the colour and the mask into the registers the last store reads (SEL / S0..S3), op603 #0, FLAG0, #1 + op482 skip, pack, op456 (coverage & mask), op13973 store
 * and group g + 1 follows INSIDE that scope (seven nested scopes, all pushed #1).  A lane whose next group is empty skips to the pops and stores its own colour there (the registers S / SEL it left behind);
 * the pops are #2 #2 #2 #1 (each closes two scopes, the skip jumps of two scopes share a label).  Everything that does not read the destination (source terms, factors) is computed once, in group 0 (g_memo). */
static bool frag_upper_mrt_blend(void);
static void emit_move(struct ctx *c, unsigned dst, struct val v);
static void frag_lstcol(struct ctx *c, unsigned id, struct agx3_op sdata, unsigned mask, unsigned off);
static struct agx3_op bm_half(unsigned t, unsigned h)
{
   return (struct agx3_op){.kind = OPK_SRC, .half = (uint8_t)((h & 1) ? 2 : 1), .off = (uint8_t)(h >> 1), .v = t};
}

static bool frag_blend_ms_ok(struct ctx *c, const struct agx3_rtfmt *fmt, unsigned nt, unsigned wm)
{
   return agx3_opts.ms == 4 && c->blend_on && c->blend_tile && !agx3_opts.mrt_blend && !frag_upper_mrt_blend() && nt == 1 && !wm && fmt->ncomp == 4 && fmt->pack == AGX3_PK_PAIRS &&
          fmt->lstcol_id == 13971 && !blend_float(fmt) && !c->tex_on && !c->ps_gentex && !agx3_opts.frag_tail && !c->f->ps_discard && !c->fdepth_set && !agx3_opts.ps_uav_side &&
          !agx3_opts.rt_mixed && !agx3_opts.rt_alpha && c->ftmask == 1 && c->ms_cv_set;
}

#define BM_GROUPS 8u
static void frag_blend_ms(struct ctx *c, const struct agx3_rtfmt *fmt)
{
   struct bst b;
   memset(&b, 0, sizeof b);
   b.dummy = b_reg(0);
   for (unsigned k = 0; k < 4; k++)
      if (!c->fout[0][k].set) {
         unsup(c, "colour component %u of render target 0 is not written by the shader (the blend reads it)", k);
         return;
      }
   g_bt = 0;
   for (unsigned k = 0; k < 4 && !c->failed; k++)
      blend_saturate(c, &c->fout[0][k].v);
   b.dry = true;
   for (unsigned k = 0; k < 4 && !c->failed; k++)
      if (blend_ch_on(fmt, k))
         (void)b_channel(c, &b, k);
   if (c->failed)
      return;
   if (b.use_bc && agx3_opts.frag_uniform_consts) {
      unsup(c, "blend constants together with --frag-consts=uniform (both want the pixel uniform window)");
      return;
   }
   const unsigned cvg = c->ms_cv;
   /* S9 (MSAA-DECODE.md 2.1): Apple's wrapper starts with the 8-byte rld form `op14981 R4L, #0x1000100040, SR_CVGINFO` (g8_ms4_blend capture, oracle v_*_s4); the plain 4-byte form
    * (#0x100000, token 1) is the one the plain 4x programs of the oracle use mid-program.  The token pass keeps the flag bits, so the immediate carries 0x1000000040 here. */
   for (unsigned b = 0; b < c->f->nblocks; b++)
      for (unsigned k = 0; k < c->f->blocks[b].n; k++) {
         struct agx3_instr *ri = &c->f->blocks[b].ins[k];
         if (ri->id == 14981 && ri->nops == 4 && ri->ops[2].kind == OPK_SR && ri->ops[2].v == SR_CVGINFO && ri->ops[0].v == cvg)
            ri->ops[1].imm = 0x1000000040ull;
      }
   unsigned H = new_tuple(c, 2), S[4], SEL = agx3_new_vreg(c->f), lab[BM_GROUPS], nlab = 0, sel[BM_GROUPS];
   for (unsigned k = 0; k < 4; k++)
      S[k] = agx3_new_vreg(c->f);
   struct val sv[4];
   memset(&g_memo, 0, sizeof g_memo);
   g_memo.on = true;
   EMIT(c, 14764, OP_I(0), OP_I(2), OP_I(0x8));
   EMIT(c, 14753, OP_DT(H, 2), OP_I(0x1800000), OP_SL(cvg), OP_I(0), OP_I(0), OP_I(0), OP_I(0));
   sel[0] = agx3_new_vreg(c->f);
   /* MSBLSEL0 (MSAADEC203, HW ht1129T093xxx: msblend 2 / 13 -> 13 / 13): the FIRST group selector of Apple's wrapper is `op454 R11H, #0x80000000, R5L, #0x0, #0xff` (oracle v_*_s4 offset 0x62, capture g8_ms4_blend);
    * the later selectors (and our old form of this one) carry #0x0 and lose one sample of the first group's mask: three of four samples were written */
   EMIT(c, 454, OP_DL(sel[0]), OP_I(0x80000000ull), bm_half(H, 0), OP_I(0), OP_I(0xff));
   for (unsigned g = 0; g < BM_GROUPS && !c->failed; g++) {
      const bool last = g == BM_GROUPS - 1;
      unsigned P = agx3_new_vreg(c->f);
      EMIT(c, 13001, OP_D(P), OP_I(0), OP_I(0xf0), OP_I(0), OP_SL(sel[g]), OP_I(0), OP_I(0), OP_I(0), OP_I(0));
      if (!last) {
         sel[g + 1] = agx3_new_vreg(c->f);
         if (g & 1)
            EMIT(c, 454, OP_DL(sel[g + 1]), OP_I(0), bm_half(H, (g + 1) / 2), OP_I(0), OP_I(0xff));          /* byte 0 of half (g + 1) / 2 ... */
         else
            EMIT(c, 17195, OP_DL(sel[g + 1]), OP_I(0), OP_I(0), bm_half(H, g / 2), OP_I(0), OP_I(8), OP_I(0x20));      /* ... or byte 1 of the half of g */
      }
      /* the destination stage: unpack the tile colour, then every channel's arithmetic (the group's own values: g_memo repeats nothing that is independent of them) */
      memset(b.cache, 0, sizeof b.cache);
      b.dry = true;
      for (unsigned k = 0; k < 4; k++)
         b.need_d[k] = false;
      g_memo.on = false;
      for (unsigned k = 0; k < 4; k++)
         (void)b_channel(c, &b, k);
      g_memo.on = true;
      g_memo.seq = 0;
      memset(b.cache, 0, sizeof b.cache);
      b.dry = false;
      if (b.need_d[0] || b.need_d[1]) {
         unsigned t = new_tuple(c, 2);
         EMIT(c, 14433, OP_DT(t, 2), OP_I(0), OP_I(4), OP_SL(P), OP_I(0));
         b.d[0] = (struct val){.k = VK_REG, .v = t, .tup = 1, .comp = 0};
         b.d[1] = (struct val){.k = VK_REG, .v = t, .tup = 1, .comp = 1};
         bm_mark(b.d[0]);
      }
      if (b.need_d[3]) {
         unsigned t = new_tuple(c, 2);
         EMIT(c, 14433, OP_DT(t, 2), OP_I(0), OP_I(4), OP_SH(P), OP_I(0));
         b.d[2] = (struct val){.k = VK_REG, .v = t, .tup = 1, .comp = 0};
         b.d[3] = (struct val){.k = VK_REG, .v = t, .tup = 1, .comp = 1};
         bm_mark(b.d[2]);
      } else if (b.need_d[2]) {
         unsigned t = agx3_new_vreg(c->f);
         EMIT(c, 14432, OP_D(t), OP_I(0), OP_I(4), OP_SH(P), OP_I(0));
         b.d[2] = (struct val){.k = VK_REG, .v = t};
         bm_mark(b.d[2]);
      }
      for (unsigned k = 0; k < 4 && !c->failed; k++)
         sv[k] = b_channel(c, &b, k);
      if (c->failed)
         break;
      /* the registers the final store reads: this group's colour and mask (a channel that is not blended keeps the shader's value) */
      for (unsigned k = 0; k < 4; k++)
         emit_move(c, S[k], blend_ch_on(fmt, k) ? sv[k] : c->fout[0][k].v);
      EMIT(c, 610, OP_DL(SEL), OP_I(0), OP_SL(sel[g]), OP_I(0));
      if (!last) {
         if (g == 0)
            EMIT(c, 14764, OP_I(0), OP_I(2), OP_I(0xc));
         lab[nlab] = c->nlabel++;
         EMIT(c, 11172, OP_F(0), OP_I(0), OP_I(0xc), OP_SL(sel[g + 1]), OP_I(0), OP_I(0));
         EMIT(c, 603, OP_I(0), OP_F(0), OP_I(1));
         EMIT(c, 482, OP_I(0), OP_L(lab[nlab]));
         nlab++;
         unsigned PP = agx3_new_vreg(c->f), m = agx3_new_vreg(c->f);
         struct packplan pl[2];
         for (unsigned h = 0; h < 2 && !c->failed; h++) {
            struct val a = b_reg(S[2 * h]), bb = b_reg(S[2 * h + 1]);
            frag_plan_pack(c, h + 1, fmt->pack_mode[h], a, bb, &pl[h]);
         }
         if (c->failed)
            break;
         for (unsigned h = 0; h < 2; h++)
            frag_emit_pack(c, PP, &pl[h]);
         EMIT(c, 456, OP_DL(m), OP_I(0), OP_SL(cvg), OP_I(0), OP_SL(sel[g]), OP_I(0));
         const unsigned saved = c->ms_cv;
         c->ms_cv = m;
         frag_lstcol(c, 13971, OP_S(PP), fmt->lstcol_mask, 0);
         c->ms_cv = saved;
         c->nlstcol++;
      }
   }
   g_memo.on = false;
   if (c->failed)
      return;
   /* the pops: pairs from the innermost scope, the odd outermost one last; each pop has the label its scopes' skips jump to in front of it */
   unsigned open = nlab, popped = 0;
   while (open) {
      unsigned take = open >= 2 ? 2 : 1;
      /* the scopes open - take .. open - 1 (0-based) close here; their op482 labels are lab[]: scopes share one label per pop, so the extra labels are bound by the 482s themselves */
      unsigned L0 = lab[open - 1];
      for (unsigned q = 0; q + 1 < take; q++) {
         /* the second scope of the pair jumps to the same label: rewrite its op482 target */
         for (unsigned bi = 0; bi < c->f->nblocks; bi++)
            for (unsigned ii = 0; ii < c->f->blocks[bi].n; ii++) {
               struct agx3_instr *x = &c->f->blocks[bi].ins[ii];
               if (x->id == 482 && x->ops[1].v == lab[open - 2 - q])
                  x->ops[1].v = L0;
            }
      }
      EMIT(c, AGX3_ID_LABEL, OP_L(L0));
      EMIT(c, 597, OP_I(AGX3_POP_WORD), OP_I(take));
      open -= take;
      popped += take;
   }
   (void)popped;
   struct packplan pl[2];
   unsigned PP = agx3_new_vreg(c->f), m = agx3_new_vreg(c->f);
   for (unsigned h = 0; h < 2 && !c->failed; h++)
      frag_plan_pack(c, h + 1, fmt->pack_mode[h], b_reg(S[2 * h]), b_reg(S[2 * h + 1]), &pl[h]);
   if (c->failed)
      return;
   for (unsigned h = 0; h < 2; h++)
      frag_emit_pack(c, PP, &pl[h]);
   EMIT(c, 456, OP_DL(m), OP_I(0), OP_SL(cvg), OP_I(0), OP_SL(SEL), OP_I(0));
   c->ms_cv = m;
   frag_lstcol(c, 13971, OP_S(PP), fmt->lstcol_mask, 0);
   c->nlstcol++;
   EMIT(c, 14763, OP_I(0), OP_I(0x20c));
}

/* a partial colour write mask, with or without blending (r_bl_mask = r + a; P9HANG round 25, oracle nb_{rgb,gba,rb,g,a} and bl_{premul,alpha,dual}_{rgb,ra,a,gba}): only the
 * written channels are computed and they are packed in order, without gaps; the store mask says which target channels they are, in D3D's order (r 1, g 2, b 4, a 8) shifted by 4 (the
 * oracle: MTLColorWriteMask red|green|blue -> #0x70, green -> #0x20, alpha -> #0x80).  One or two channels: one half (`packflt R0L` of the pair / op10245 of the one) and the half store
 * `lstcol 13963 R0L`; three: the pair in R0L, the third with op10245 in R0H and the full-register store `lstcol 13971 R0`.  A blending program (the tile was read at its start) waits #0x4
 * before the store, like the full one; the FR2 colour mask carries the bits in Metal's order (generator). */
static void frag_lstcol(struct ctx *c, unsigned id, struct agx3_op sdata, unsigned mask, unsigned off);
static void frag_epilogue_masked(struct ctx *c, const struct agx3_rtfmt *fmt, unsigned wm)
{
   if (strcmp(fmt->name, "rgba8_unorm") && strcmp(fmt->name, "bgra8_unorm")) {
      unsup(c, "a colour write mask on a %s target (the oracle forms are for rgba8 / bgra8 unorm)", fmt->name);
      return;
   }
   if (c->ftmask != 1 && !(c->blend_on && c->ftmask == 3)) {
      unsup(c, "a colour write mask together with several render targets");
      return;
   }
   unsigned ch[4], n = 0;
   for (unsigned k = 0; k < 4; k++)
      if (wm >> k & 1)
         ch[n++] = k;
   if (c->blend_on) {
      frag_blend_apply(c);          /* the written channels are blended (blend_ch_on), the others are left as the shader returned them */
      if (c->failed)
         return;
   }
   for (unsigned q = 0; q < n; q++)
      if (!c->fout[0][ch[q]].set) {
         unsup(c, "colour component %u of render target 0 is not written by the shader", ch[q]);
         return;
      }
   if (agx3_opts.frag_uniform_consts)
      frag_collect_uniforms(c);
   if (c->failed)
      return;
   unsigned P = agx3_new_vreg(c->f);
   if (n >= 2) {
      struct packplan pl;
      frag_plan_pack(c, 1, 4, c->fout[0][ch[0]].v, c->fout[0][ch[1]].v, &pl);
      if (c->failed)
         return;
      frag_emit_pack(c, P, &pl);
   }
   if (n != 2) {
      unsigned src = 0;
      struct val v = c->fout[0][ch[n - 1]].v;
      if (v.k == VK_FF || v.k == VK_FFSEL || v.b) {
         unsup(c, "a boolean / front-facing marker as a single stored colour channel");
         return;
      }
      gather(c, &v, 1, &src);
      EMIT(c, 10245, n == 3 ? OP_DH(P) : OP_DL(P), OP_I(0), OP_I(4), OP_S(src), OP_I(0));
   }
   if (!agx3_opts.frag_tail && !c->ps_pixwait && !c->blend_tile)
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
   EMIT(c, 14764, OP_I(0), OP_I(2), OP_I(c->blend_tile ? 0x4 : 0xc));
   frag_lstcol(c, n == 3 ? 13971 : 13963, n == 3 ? OP_S(P) : OP_SL(P), wm << 4, 0);
   c->nlstcol++;
   EMIT(c, 14763, OP_I(0), OP_I(0x20c));
}

/* INTRT: integer targets of 8 / 16-bit channels (AGX3_PK_INT; oracle ./scratch/intrt/probes, rows capg_rows_intrt.tsv).  The probes give the target a flat-varying value, so nothing can be hoisted:
 * Apple clamps and merges per pixel (GG3R's constant-buffer probes had both in the uniform preamble, the only reason they showed "no per-pixel form").  Per stored channel k:
 *   8 bit uint     c = op12289 cc 9 (umin) r, #0xff                                    (v_RGBA8Uint)
 *   8 bit sint     t = op12289 cc 0xd (smin) r, #0x7f; c = op12300 cc 0xe (smax) t, K   (v_RGBA8Sint; K = -128)
 *                  then op454 c.L & 0xff for a signed channel and for every channel of r8 / rg8 (v_RGBA8Sint, v_RG8Uint, v_R8Uint; not for rgba8 uint: v_RGBA8Uint, m1 / m10)
 *   16 bit         c = op12300 cc 9 r, K (0xffff); sint: cc 0xd K (0x7fff), then cc 0xe K (-0x8000)   (v_RG16Uint, v_RG16Sint, v_R16Sint)
 *   rgb10a2 uint   as 16-bit uint with K = 1023 (r g b) / 3 (a).  [U] Apple clamps all four to 0xffff and leaves the rest to the tile format (v_RGB10A2Uint = v_RGBA16Uint); the exact
 *                  clamp gives the same pixels for every value Apple's tile conversion keeps, clamping or not
 *   Apple reads K from uniforms of its constant pool (U0 / U1); ours are ldimm registers (the native path has no constant pool), the register form of op12300 is Apple's (rc_u, rc_s).
 * The merge (the stored channels in order: all of them, or the written ones of a partial mask, m*_ probes):
 *   8 bit          one channel: its low half; two: P.L = op15359(c0.L, c1.L, #8, #8); three: P.L as two, P.H = op610 <- c2.L (m14_RGBA8Uint); four: P.L and P.H by op15359
 *                  store lstcol 13963 P.L (one, two channels) / 13971 P (three, four), mask = channels << 4
 *   16 bit         one channel: its low half, lstcol 13963; a pair: the clamp of the first writes P, op610 P.H <- c1.L, lstcol 13971; four: two pairs, QBUILD, lstcol 13987; mask = channels << 4 | 1
 *                  three: refused (Apple's op13979 of a three-half tuple, m14_RGBA16Uint / m7_RGBA16Sint: no tuple of halves in our allocator)
 * Integer targets do not blend (D3D: the blend state of an integer target is ignored; Metal refuses it, bl_RGBA8Uint): agx3_compile_shader_key clears it.  false = refused (c->failed) */
static unsigned int_bound(struct ctx *c, uint32_t v)
{
   unsigned d = agx3_new_vreg(c->f);

   EMIT(c, 12715, OP_D(d), OP_I(0), OP_I(v));
   return d;
}

static void int_clamp(struct ctx *c, const struct agx3_rtfmt *fmt, unsigned k, unsigned r, unsigned d, const unsigned *K)
{
   const unsigned bits = fmt->pack_mode[0], sgn = fmt->pack_mode[1];
   unsigned t;

   if (bits == 8 && !sgn) {
      EMIT(c, 12289, OP_D(d), OP_I(0), OP_I(0x9), OP_S(r), OP_I(0), OP_I(0xff), OP_S(r), OP_I(0), OP_I(0xff));
      return;
   }
   if (!sgn) {
      const unsigned b = bits == 10 && k == 3 ? K[1] : K[0];
      EMIT(c, 12300, OP_D(d), OP_I(0), OP_I(0x9), OP_S(r), OP_I(0), OP_S(b), OP_I(0), OP_S(r), OP_I(0), OP_S(b), OP_I(0));
      return;
   }
   t = agx3_new_vreg(c->f);
   if (bits == 8)
      EMIT(c, 12289, OP_D(t), OP_I(0), OP_I(0xd), OP_S(r), OP_I(0), OP_I(0x7f), OP_S(r), OP_I(0), OP_I(0x7f));
   else
      EMIT(c, 12300, OP_D(t), OP_I(0), OP_I(0xd), OP_S(r), OP_I(0), OP_S(K[0]), OP_I(0), OP_S(r), OP_I(0), OP_S(K[0]), OP_I(0));
   EMIT(c, 12300, OP_D(d), OP_I(0), OP_I(0xe), OP_S(t), OP_I(0), OP_S(K[1]), OP_I(0), OP_S(t), OP_I(0), OP_S(K[1]), OP_I(0));
}

/* r[k] = the register of channel k (k < fmt->ncomp); chm = the channels to store.  Out: the store data, the lstcol id and mask */
static bool frag_int_prepare(struct ctx *c, const struct agx3_rtfmt *fmt, const unsigned *r, unsigned chm, struct agx3_op *sdata, unsigned *id, unsigned *mask)
{
   const unsigned bits = fmt->pack_mode[0], sgn = fmt->pack_mode[1];
   unsigned ch[4], n = 0, K[2] = {0, 0}, cv[4];

   if (!(agx3_opts.gg_mask & AGX3_GG_INTRT)) {
      unsup(c, "render target format %s needs AGX3C_GG_INTRT (the per-pixel integer clamp and merge)", fmt->name);
      return false;
   }
   for (unsigned k = 0; k < fmt->ncomp; k++)
      if (chm >> k & 1)
         ch[n++] = k;
   if (bits != 8 && n == 3) {
      unsup(c, "a colour write mask of three channels on a %s target (Apple stores them with op13979 from a tuple of three halves, which our allocator has no class for)", fmt->name);
      return false;
   }
   if (bits == 8 && sgn)
      K[1] = int_bound(c, 0xffffff80u);
   else if (bits == 16)
      K[0] = int_bound(c, sgn ? 0x7fffu : 0xffffu);
   else if (bits == 10) {
      K[0] = int_bound(c, 0x3ffu);
      K[1] = int_bound(c, 0x3u);
   }
   if (bits == 16 && sgn)
      K[1] = int_bound(c, 0xffff8000u);
   *mask = chm << 4 | (bits == 8 ? 0u : 1u);
   if (bits == 8) {
      unsigned P = agx3_new_vreg(c->f);

      for (unsigned q = 0; q < n; q++) {
         cv[q] = agx3_new_vreg(c->f);
         int_clamp(c, fmt, ch[q], r[ch[q]], cv[q], K);
      }
      if (sgn || fmt->ncomp <= 2)
         for (unsigned q = 0; q < n; q++) {
            unsigned m = agx3_new_vreg(c->f);

            EMIT(c, 454, OP_DL(m), OP_I(0), OP_SL(cv[q]), OP_I(0), OP_I(0xff));
            cv[q] = m;
         }
      if (n == 1) {
         *sdata = OP_SL(cv[0]);
         *id = 13963;
         return true;
      }
      EMIT(c, 15359, OP_DL(P), OP_I(0), OP_SL(cv[0]), OP_I(0), OP_SL(cv[1]), OP_I(0), OP_I(8), OP_I(8));
      if (n == 3)
         EMIT(c, 610, OP_DH(P), OP_I(0), OP_SL(cv[2]), OP_I(0));
      else if (n == 4)
         EMIT(c, 15359, OP_DH(P), OP_I(0), OP_SL(cv[2]), OP_I(0), OP_SL(cv[3]), OP_I(0), OP_I(8), OP_I(8));
      *sdata = n == 2 ? OP_SL(P) : OP_S(P);
      *id = n == 2 ? 13963 : 13971;
      return true;
   }
   if (n == 1) {
      cv[0] = agx3_new_vreg(c->f);
      int_clamp(c, fmt, ch[0], r[ch[0]], cv[0], K);
      *sdata = OP_SL(cv[0]);
      *id = 13963;
      return true;
   }
   for (unsigned h = 0; h < n / 2; h++) {             /* the second channel first: the clamp of the first writes the pair register, op610 fills its high half right after it */
      unsigned hi = agx3_new_vreg(c->f);

      int_clamp(c, fmt, ch[2 * h + 1], r[ch[2 * h + 1]], hi, K);
      cv[h] = agx3_new_vreg(c->f);
      int_clamp(c, fmt, ch[2 * h], r[ch[2 * h]], cv[h], K);
      EMIT(c, 610, OP_DH(cv[h]), OP_I(0), OP_SL(hi), OP_I(0));
   }
   if (n == 2) {
      *sdata = OP_S(cv[0]);
      *id = 13971;
      return true;
   }
   {
      unsigned data = new_tuple(c, 2);
      struct agx3_op ops[3] = {OP_DT(data, 2), OP_S(cv[0]), OP_S(cv[1])};

      emit_ops(c, AGX3_ID_QBUILD, ops, 3);
      *sdata = OP_ST(data, 2);
      *id = 13987;
   }
   return true;
}

/* INTRT: a partial colour write mask on an integer target (oracle m*_ probes: only the written channels are clamped, merged densely and stored, lstcol mask = the channels) */
static void frag_epilogue_int_masked(struct ctx *c, const struct agx3_rtfmt *fmt, unsigned wm)
{
   unsigned r[4] = {0, 0, 0, 0}, id = 0, mask = 0;
   struct agx3_op sdata;

   if (c->ftmask != 1) {
      unsup(c, "a colour write mask on an integer target together with several render targets");
      return;
   }
   for (unsigned k = 0; k < fmt->ncomp && !c->failed; k++) {
      const struct val *v = &c->fout[0][k].v;

      if (!(wm >> k & 1))
         continue;
      if (!c->fout[0][k].set) {
         unsup(c, "colour component %u of render target 0 is not written by the shader", k);
         return;
      }
      if (v->k == VK_FF || v->k == VK_FFSEL || v->b) {
         unsup(c, "a boolean / front-facing marker as a colour of format %s", fmt->name);
         return;
      }
      gather(c, &c->fout[0][k].v, 1, &r[k]);
   }
   if (c->failed || !frag_int_prepare(c, fmt, r, wm, &sdata, &id, &mask))
      return;
   if (!agx3_opts.frag_tail && !c->ps_pixwait)
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
   EMIT(c, 14764, OP_I(0), OP_I(2), OP_I(0xc));
   EMIT(c, id, sdata, OP_I(0), OP_I(mask), OP_I(0), OP_I(1), OP_I(0), OP_I(0), OP_I(0));
   c->nlstcol++;
   EMIT(c, 14763, OP_I(0), OP_I(0x20c));
}

/* formats whose colour is not packed in unorm pairs.  Per format the instructions of the capture (docs/GAPS.md G4):
 *   f16:     `f16fma 990 Pk.L / Pk.H = component` for every component, the halves of one register per component pair (r16f: one half), then lstcol of P (13963 R0L, 13971 R0) or of the pair P0_P1 (13987)
 *   none:    the 32-bit values as they are: r32f / r32uint `lstcol 13995 R`, rgba32f `lstcol 14019` of a quad
 *   rgb10a2: `packflt 14568 P, #0, #8, r, g, b, a` + `lstcol 13995 P`
 * A tuple store data (pair / quad) is built by QBUILD from the registers (Apple's code computes into the tuple directly; the result is the same). */
/* the data operand of the store of render target `loc` in the format of the table row: the packing instructions are emitted here (GG3R: split from the single-target store so that the
 * mixed-target epilogue shares them).  false = refused (c->failed) */
static bool frag_wide_prepare(struct ctx *c, const struct agx3_rtfmt *fmt, unsigned loc, struct agx3_op *sdata)
{
   unsigned r[4], P[2] = {0, 0}, data = 0;

   for (unsigned k = 0; k < fmt->ncomp; k++) {
      const struct val *v = &c->fout[loc][k].v;
      if (v->k == VK_FF || v->k == VK_FFSEL || v->b) {
         unsup(c, "a boolean / front-facing marker as a colour of format %s", fmt->name);
         return false;
      }
   }
   gather(c, &c->fout[loc][0].v, 1, &r[0]);
   for (unsigned k = 1; k < fmt->ncomp && !c->failed; k++)
      gather(c, &c->fout[loc][k].v, 1, &r[k]);
   if (c->failed)
      return false;
   if (fmt->pack == AGX3_PK_INT && !(agx3_opts.gg_mask & AGX3_GG_INTRT) && fmt->ncomp == 1) {
      *sdata = fmt->lstcol_half ? OP_SL(r[0]) : OP_S(r[0]);       /* without the bit: r8 / r16 uint / sint as package 186 (the value's low half, no clamp) */
      return true;
   }
   if (fmt->pack == AGX3_PK_INT) {
      unsigned id, mask;

      return frag_int_prepare(c, fmt, r, (1u << fmt->ncomp) - 1, sdata, &id, &mask);
   }
   switch (fmt->pack) {
   case AGX3_PK_F16:
      for (unsigned k = 0; k < fmt->ncomp; k++) {
         if ((k & 1) == 0)
            P[k / 2] = agx3_new_vreg(c->f);
         EMIT(c, 990, (k & 1) ? OP_DH(P[k / 2]) : OP_DL(P[k / 2]), OP_I(0), OP_S(r[k]), OP_I(0), OP_I(0x80));
      }
      break;
   case AGX3_PK_P16:      /* GG3R oracle R16Unorm / RG16Unorm / RGBA16Snorm: one component into the low half, a pair into a whole register */
      if (fmt->ncomp == 1) {
         P[0] = agx3_new_vreg(c->f);
         EMIT(c, 10245, OP_DL(P[0]), OP_I(0), OP_I(fmt->pack_mode[0]), OP_S(r[0]), OP_I(0));
         break;
      }
      for (unsigned h = 0; h < fmt->ncomp / 2; h++) {
         P[h] = agx3_new_vreg(c->f);
         EMIT(c, 10257, OP_D(P[h]), OP_I(0), OP_I(fmt->pack_mode[0]), OP_S(r[2 * h]), OP_I(0), OP_S(r[2 * h + 1]), OP_I(0));
      }
      break;
   case AGX3_PK_RGB10A2:
      P[0] = agx3_new_vreg(c->f);
      EMIT(c, 14568, OP_D(P[0]), OP_I(0), OP_I(fmt->pack_mode[0]), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0), OP_S(r[2]), OP_I(0), OP_S(r[3]), OP_I(0));
      break;
   case AGX3_PK_RG11B10:
      P[0] = agx3_new_vreg(c->f);
      EMIT(c, 14567, OP_D(P[0]), OP_I(0), OP_I(fmt->pack_mode[0]), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0), OP_S(r[2]), OP_I(0));
      break;
   default:
      P[0] = r[0];
      break;
   }
   if (fmt->lstcol_tup) {
      unsigned n = fmt->lstcol_tup;
      struct agx3_op ops[5];

      data = new_tuple(c, n);
      ops[0] = OP_DT(data, n);
      for (unsigned k = 0; k < n; k++)
         ops[1 + k] = OP_S(fmt->pack == AGX3_PK_F16 || fmt->pack == AGX3_PK_P16 ? P[k] : r[k]);
      emit_ops(c, AGX3_ID_QBUILD, ops, 1 + n);
      *sdata = OP_ST(data, n);
   } else
      *sdata = fmt->lstcol_half ? OP_SL(P[0]) : OP_S(P[0]);
   return true;
}

/* MSCOLOR (AGX3_PK_SAMPLES; M1 oracle fs_col_s2 / s4, f4_*_s4, interp_*_s4, capg_rows_mscolor.tsv): a multisample pixel program reads the coverage into a half (rld16 T.L = SR_CVGINFO; at the start of the program,
 * behind the interpolation preamble; behind the coverage frame of a sample-mask output) and its colour store is the coverage form: op(1x id + 2) data, #0, #mask, #sel, T.L, #0, #0, #0, #0.  Only the plain single-target
 * colour store has an oracle form here: blending, a partial write mask, several targets, depth / stencil outputs, discard and UAV side effects are refused at multisample */
static bool frag_writes_colour(nir_shader *nir)
{
   nir_foreach_function_impl(impl, nir)
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block)
            if (instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_store_output &&
                nir_intrinsic_io_semantics(nir_instr_as_intrinsic(instr)).location >= FRAG_RESULT_DATA0)
               return true;
   return false;
}

static bool frag_discards(nir_shader *nir)
{
   nir_foreach_function_impl(impl, nir)
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block)
            if (instr->type == nir_instr_type_intrinsic && (nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_demote_if || nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_demote ||
                nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_terminate_if || nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_terminate))
               return true;
   return false;
}

static void frag_ms_read(struct ctx *c)
{
   c->ms_cv = agx3_new_vreg(c->f);
   c->ms_cv_set = true;
   EMIT(c, 14981, OP_DL(c->ms_cv), OP_I(0), OP_SR(SR_CVGINFO), OP_I(0));
}

static unsigned frag_ms_store_id(unsigned id)
{
   switch (id) {
   case 13963: return 13965;
   case 13971: return 13973;
   case 13987: return 13989;
   case 13995: return 13997;
   case 14019: return 14021;
   default: return 0;
   }
}

/* the colour store of target 0: the 1x form, or at multisample the coverage form (an id without a decoded coverage form is refused) */
static void frag_lstcol(struct ctx *c, unsigned id, struct agx3_op sdata, unsigned mask, unsigned off)
{
   if (!agx3_opts.ms) {
      EMIT(c, id, sdata, OP_I(0), OP_I(mask), OP_I(off), OP_I(1), OP_I(0), OP_I(0), OP_I(0));
      return;
   }
   unsigned mid = frag_ms_store_id(id);
   if (!mid || !c->ms_cv_set) {
      unsup(c, "colour store op%u at %u samples (no oracle form of its coverage store)", id, agx3_opts.ms);
      return;
   }
   EMIT(c, mid, sdata, OP_I(0), OP_I(mask), OP_I(off), OP_SL(c->ms_cv), OP_I(0), OP_I(0), OP_I(0), OP_I(0));
}

static void frag_epilogue_wide(struct ctx *c, const struct agx3_rtfmt *fmt)
{
   struct agx3_op sdata;

   if (!frag_wide_prepare(c, fmt, 0, &sdata))
      return;
   if (!agx3_opts.frag_tail && !c->ps_pixwait && !c->blend_tile)
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
   EMIT(c, 14764, OP_I(0), OP_I(2), OP_I(c->blend_tile ? 0x4 : 0xc));     /* a blending program (the tile was read): #0x4, oracle bl_RGBA16Float */
   frag_lstcol(c, fmt->lstcol_id, sdata, fmt->lstcol_mask, 0);
   c->nlstcol++;
   EMIT(c, 14763, OP_I(0), OP_I(0x20c));
}

/* GG3R R.2: targets of different formats and / or gaps (a NULL slot is a key format NONE: its shader output is dropped, the stores are numbered densely).  Oracle: mrt3 (rgba16f, rgba8, r32f),
 * mrt3b, mrt4 (rgba8, r8, rgba16u, rg16f), mrt2 (rgba32f, r8u) of ./scratch/gg3spec/probes/rtfmt.  The tile offset of a target (the selector operand of its lstcol) is the end of the previous
 * target rounded up to the format's component alignment (agx3_rtfmt_align): 0 / 8 / 12 in mrt3, 0 / 4 / 6 / 14 in mrt4.  The stores keep the structure of the equal-format several-target
 * epilogue (r_mrt4): targets 3 and up behind one wait #0xc, target 2 behind #0xc0, target 1 behind #0x30, target 0 behind #0xc, then #0x20c.  No blending, no write mask. */
static void frag_epilogue_mixed(struct ctx *c)
{
   struct { unsigned loc; const struct agx3_rtfmt *f; unsigned off; struct agx3_op sdata; unsigned id, mask; bool skip; } tg[8];
   unsigned nt = 0, end = 0, nskip = 0;

   if (!agx3_opts.mrt_blend && (c->blend_on || agx3_opts.blend.write_mask)) {
      unsup(c, "blending or a colour write mask together with render targets of different formats (no oracle program)");
      return;
   }
   for (unsigned t = 0; t < 8; t++) {
      if (!agx3_opts.rt_fmt_t[t])
         continue;
      tg[nt].loc = t;
      tg[nt].f = agx3_rtfmt_find(agx3_opts.rt_fmt_t[t]);
      if (!tg[nt].f) {
         unsup(c, "render target %u: format %s has no epilogue", t, agx3_opts.rt_fmt_t[t]);
         return;
      }
      tg[nt].skip = false;
      if (!(c->ftmask >> t & 1)) {
         /* MSWM0 (MSAA202, oracle wm0_s1 / wm0_s4): a bound target the shader writes nothing of has write mask 0 in the pipeline: Apple emits NO store for it, keeps its tile offset, and ends with
          * pixrel #0x200 | the wait of the last stored target (pixwait #2 #0x30, one op13971 at tile offset #0x4, pixrel #0x230) */
         if (!(agx3_opts.gg_mask & (AGX3_GG_MSWM0 | AGX3_GG_MRT4U))) {
            unsup(c, "render target %u is bound but the pixel shader writes no component of it (SV_Target%u)", t, t);
            return;
         }
         tg[nt].skip = true;
         nskip++;
      }
      tg[nt].off = (end + agx3_rtfmt_align(tg[nt].f) - 1) & ~(agx3_rtfmt_align(tg[nt].f) - 1);
      end = tg[nt].off + agx3_rtfmt_bytes(tg[nt].f);
      tg[nt].id = tg[nt].f->lstcol_id;
      tg[nt].mask = tg[nt].f->lstcol_mask;
      nt++;
   }
   if (nt == 0 || nskip == nt) {
      unsup(c, "no bound render target in the key");
      return;
   }
   /* MRT4U (CLIPMAT, oracle mrt4.metal: three plain stores, none for the unwritten target 3; capture g13_mrt4_unwritten3): trailing unwritten targets next to more than three targets */
   bool trail = true;
   for (unsigned j = 0, seen = 0; j < nt; j++)
      if (tg[j].skip)
         seen = 1;
      else if (seen)
         trail = false;
   if (nskip && nt > 3 && !((agx3_opts.gg_mask & AGX3_GG_MRT4U) && trail && !agx3_opts.ms)) {
      unsup(c, "MSWM0: an unwritten render target together with more than three targets (no oracle program)");
      return;
   }
   if (nskip && !(agx3_opts.gg_mask & AGX3_GG_MSWM0) && !(trail && !agx3_opts.ms)) {
      unsigned f = 0;
      while (!tg[f].skip)
         f++;
      unsup(c, "render target %u is bound but the pixel shader writes no component of it (SV_Target%u)", tg[f].loc, tg[f].loc);
      return;
   }
   unsigned w0 = 0;
   while (tg[w0].skip)
      w0++;
   for (unsigned j = w0 + 1; agx3_opts.ms && j < nt; j++)
      if (tg[j].skip)
         continue;
      else if (tg[j].f != tg[w0].f || tg[w0].f->lstcol_id != 13971) {
         unsup(c, "targets of different formats at %u samples (the oracle's masked several-target programs are rgba8)", agx3_opts.ms);
         return;
      }
   if (agx3_opts.mrt_blend)                           /* GG3B: the blend arithmetic of every blended target replaces its colour components (the tile loads were issued by the prologue) */
      for (unsigned j = 0; j < nt && !c->failed; j++) {
         if (!mrt_blends(tg[j].loc))
            continue;
         frag_blend_apply_t(c, tg[j].f, tg[j].loc);
         g_bt = 0;
      }
   if (c->failed)
      return;
   for (unsigned j = 0; j < nt; j++)
      for (unsigned k = 0; !tg[j].skip && k < tg[j].f->ncomp; k++)
         if (!c->fout[tg[j].loc][k].set) {
            c->fout[tg[j].loc][k].set = true;
            c->fout[tg[j].loc][k].v = (struct val){.k = VK_CONST, .v = k == 3 ? 0x3f800000u : 0u};
         }
   if (agx3_opts.frag_uniform_consts)
      frag_collect_uniforms(c);
   if (c->failed)
      return;
   for (unsigned j = nt; j-- > 0;) {                /* the packs, highest target first (the captured order of r_mrt4) */
      const struct agx3_rtfmt *f = tg[j].f;
      const unsigned loc = tg[j].loc;
      if (tg[j].skip)
         continue;
      g_bt = loc;
      const unsigned wm = agx3_opts.mrt_blend ? partial_wmask(f) : 0;
      g_bt = 0;

      if (wm) {                                      /* GG3B: a partial write mask of this target (oracle m2_w1_* m4_w1_*: the forms of frag_epilogue_masked) */
         if (strcmp(f->name, "rgba8_unorm") && strcmp(f->name, "bgra8_unorm")) {
            unsup(c, "render target %u: a colour write mask on a %s target (the oracle forms are for rgba8 / bgra8 unorm)", loc, f->name);
            return;
         }
         unsigned ch[4], n = 0, MP = agx3_new_vreg(c->f);
         for (unsigned k = 0; k < 4; k++)
            if (wm >> k & 1)
               ch[n++] = k;
         if (n >= 2) {
            struct packplan pl;
            frag_plan_pack(c, 1, 4, c->fout[loc][ch[0]].v, c->fout[loc][ch[1]].v, &pl);
            if (c->failed)
               return;
            frag_emit_pack(c, MP, &pl);
         }
         if (n != 2) {
            unsigned src = 0;
            struct val v = c->fout[loc][ch[n - 1]].v;
            if (v.k == VK_FF || v.k == VK_FFSEL || v.b) {
               unsup(c, "a boolean / front-facing marker as a single stored colour channel");
               return;
            }
            gather(c, &v, 1, &src);
            EMIT(c, 10245, n == 3 ? OP_DH(MP) : OP_DL(MP), OP_I(0), OP_I(4), OP_S(src), OP_I(0));
         }
         tg[j].sdata = n == 3 ? OP_S(MP) : OP_SL(MP);
         tg[j].id = n == 3 ? 13971 : 13963;
         tg[j].mask = wm << 4;
         continue;
      }
      if (f->pack != AGX3_PK_PAIRS) {
         if (!frag_wide_prepare(c, f, loc, &tg[j].sdata))
            return;
         continue;
      }
      unsigned P = agx3_new_vreg(c->f), r8src = 0;
      struct packplan pl[2];

      for (unsigned h = 0; h < f->ncomp / 2 && !c->failed; h++)
         frag_plan_pack(c, h + 1, f->pack_mode[h], c->fout[loc][2 * h].v, c->fout[loc][2 * h + 1].v, &pl[h]);
      if (f->ncomp == 1 && !c->failed) {
         if (c->fout[loc][0].v.k == VK_FF || c->fout[loc][0].v.k == VK_FFSEL || c->fout[loc][0].v.b) {
            unsup(c, "a boolean / front-facing marker as the r8 colour");
            return;
         }
         gather(c, &c->fout[loc][0].v, 1, &r8src);
      }
      if (c->failed)
         return;
      for (unsigned h = 0; h < f->ncomp / 2; h++)
         frag_emit_pack(c, P, &pl[h]);
      if (f->ncomp == 1)
         EMIT(c, 10245, OP_DL(P), OP_I(0), OP_I(f->pack_mode[0]), OP_S(r8src), OP_I(0));
      tg[j].sdata = f->lstcol_half ? OP_SL(P) : OP_S(P);
   }
   if (!agx3_opts.frag_tail && !c->ps_pixwait && !c->blend_tile)
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
#define MSTORE(j) do { frag_lstcol(c, tg[j].id, tg[j].sdata, tg[j].mask, tg[j].off); c->nlstcol++; } while (0)
#define STWAIT(m) EMIT(c, 14764, OP_I(0), OP_I(2), OP_I((m) & ~c->mb_waited))      /* the part of the group's wait the tile loads have not done already */
   if (nskip) {
      static const unsigned wmk[3] = {0xc, 0x30, 0xc0};
      for (unsigned j = nt; j-- > 0;) {
         if (tg[j].skip)
            continue;
         STWAIT(wmk[j]);
         MSTORE(j);
         EMIT(c, 14763, OP_I(0), OP_I(j == w0 ? 0x200 | wmk[j] : wmk[j]));
      }
      return;
   }
   if (nt == 1) {
      STWAIT(0xc);
      MSTORE(0);
      EMIT(c, 14763, OP_I(0), OP_I(0x20c));
      return;
   }
   if (nt > 3) {
      STWAIT(0xc);
      for (unsigned j = nt; j-- > 3;)
         MSTORE(j);
   }
   if (nt > 2) {
      STWAIT(0xc0);
      MSTORE(2);
      EMIT(c, 14763, OP_I(0), OP_I(0xc0));
   }
   STWAIT(0x30);
   MSTORE(1);
   EMIT(c, 14763, OP_I(0), OP_I(0x30));
   if (nt <= 3)
      STWAIT(0xc);
   MSTORE(0);
   EMIT(c, 14763, OP_I(0), OP_I(0x20c));
#undef MSTORE
#undef STWAIT
}

/* section 19: SV_Depth (oracle zd_var / zd_const / mrt2z, the r_depth_out capture; CAPTURE-G-COMPILER.md section 19).  Apple's frame, after the shader body and before the colour stores:
 *   rld16 T.L = SR_INSTVAL; op11089 T.H = f(T.L); op11095 M.L = g(T.L, T.H)   (the coverage half of the discard frame, the same operands)
 *   ldimm M.H = 0xff00 (op12716); copy U0/4 <- M; U1/4 = the depth clamped to the viewport's [near, far]
 *   pixwait #1 #0x200 (once); pixwait #0 #1; depthf (op622) #wait, U0/8, #0x100010; pixrel #0 #1
 * Apple reads [near, far] of the viewport from a driver block (the DepthOutBlock of r_depth_out, indexed by a flat varying the linked vertex program adds); we clamp to [0, 1] in the
 * program: equal for every viewport with MinDepth 0 / MaxDepth 1 (the D3D default and ANGLE's clears), a deviation for other depth ranges (section 19). */
static void frag_depth_out(struct ctx *c, bool colour_follows)
{
   if (!c->fdepth_set)
      return;
   if (agx3_opts.frag_tail && !c->ps_gentex) {
      unsup(c, "a depth output with the fs_tex template (the template owns the pixel-order wait)");
      return;
   }
   if ((c->f->ps_discard && !c->uavdisc) || c->blend_tile) {      /* UAVDISC (oracle uavdisc): a PSUAV late-depth program with the mid-program discard frame has the oracle program of the two frames */
      unsup(c, "a depth output together with discard or with a blending program (no oracle program of the two frames together)");
      return;
   }
   unsigned z, lo, hi;
   struct val zero = {.k = VK_CONST, .v = 0}, one = {.k = VK_CONST, .v = 0x3f800000u};
   gather(c, &c->fdepth, 1, &z);
   gather(c, &zero, 1, &lo);
   gather(c, &one, 1, &hi);
   if (c->failed)
      return;
   unsigned zm = agx3_new_vreg(c->f), zc = agx3_new_vreg(c->f);
   EMIT(c, 10605, OP_D(zm), OP_I(0), OP_I(7), OP_S(z), OP_I(0), OP_S(lo), OP_I(0), OP_S(z), OP_I(0), OP_S(lo), OP_I(0));    /* fmax (the code of nir_op_fmax) */
   EMIT(c, 10605, OP_D(zc), OP_I(0), OP_I(3), OP_S(zm), OP_I(0), OP_S(hi), OP_I(0), OP_S(zm), OP_I(0), OP_S(hi), OP_I(0));  /* fmin */
   unsigned T = agx3_new_vreg(c->f), M = agx3_new_vreg(c->f);
   EMIT(c, 14981, OP_DL(T), OP_I(0), OP_SR(SR_INSTVAL), OP_I(0));
   EMIT(c, 11089, OP_DH(T), OP_I(0), OP_I(0), OP_SL(T), OP_I(0x400));
   EMIT(c, 11095, OP_DL(M), OP_I(0), OP_SL(T), OP_I(0), OP_SH(T), OP_I(0x400));
   EMIT(c, 12716, OP_DH(M), OP_I(0), OP_I(0xff00));
   const unsigned zw = c->ps_img ? 8 * (c->nimgst % 4) : 0;     /* CAPIMPL5: behind the image-store windows (fs_pst: two stores, op622 U16/8; fs_texwu: one, U8/8) */
   EMIT(c, 612, OP_U(zw + 1, 4), OP_I(0), OP_I(0), OP_S(zc), OP_I(0));
   EMIT(c, 612, OP_U(zw, 4), OP_I(0), OP_I(0), OP_S(M), OP_I(0));
   if ((!agx3_opts.frag_tail || c->ps_gentex) && !c->blend_tile && !c->ps_pixwait) {
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
      c->ps_pixwait = true;
   }
   EMIT(c, 14764, OP_I(0), OP_I(0), OP_I(1));
   EMIT(c, 622, OP_I(0), OP_U(zw, 8), OP_I(0x100010));
   EMIT(c, 14763, OP_I(0), OP_I(colour_follows ? 1 : 0x201));    /* oracle donly / donlyc: a program without colour output ends the frame with pixrel #0x201 (no lstcol, no #0x20c) */
   c->f->ps_depth = true;
}

/* PSUAV, [earlydepthstencil] (oracle fs_store_e / fs_store_nce / fs_atomret_e, PSUAV.md 2): Apple's program starts with the coverage half of the discard frame, the kept half 0x100 (ldimm, no select)
 * and the cmsk, i.e. the depth / stencil test runs before the body's stores:
 *   rld16 T.L = SR_INSTVAL; op11089 T.H = f(T.L); op11095 M.L = g(T.L, T.H); ldimm M.H = 0x100 (op12716); copy U0/4 <- M; pixwait #1 #0x200; pixwait #0 #1; cmsk U0/4; pixrel #0 #1
 * The program is a discard program for the pipeline (PunchThrough, the discard ESL words): ps_discard.  Every row is in capg_rows_psuav.tsv. */
static void frag_psuav_early(struct ctx *c)
{
   unsigned T = agx3_new_vreg(c->f), M = agx3_new_vreg(c->f);
   EMIT(c, 14981, OP_DL(T), OP_I(0), OP_SR(SR_INSTVAL), OP_I(0));
   EMIT(c, 11089, OP_DH(T), OP_I(0), OP_I(0), OP_SL(T), OP_I(0x400));
   EMIT(c, 11095, OP_DL(M), OP_I(0), OP_SL(T), OP_I(0), OP_SH(T), OP_I(0x400));
   EMIT(c, 12716, OP_DH(M), OP_I(0), OP_I(AGX3_PS_DISCARD_KEEP));
   const unsigned fw = c->ps_img ? c->u_smp : 0;   /* G7IMPLB2 (g7_psuav_r32s_early C): with RW textures the coverage word is staged at the samplers' cell, U4/4 */
   EMIT(c, 612, OP_U(fw, 4), OP_I(0), OP_I(0), OP_S(M), OP_I(0));
   EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
   c->ps_pixwait = true;
   EMIT(c, 14764, OP_I(0), OP_I(0), OP_I(1));
   EMIT(c, 14347, OP_I(0), OP_U(fw, 4), OP_I(0x10));
   EMIT(c, 14763, OP_I(0), OP_I(1));
   c->discard_rel_blk = 0;
   c->discard_rel_ins = c->f->blocks[0].n - 1;
   c->f->ps_discard = true;
}

/* PSUAV without [earlydepthstencil] (oracle fs_store / fs_store_nc / fs_nocol / fs_hist): Apple tests depth after the body with the depth frame of section 19 (op622), the depth being the interpolated
 * z clamped to the viewport's range from its DepthOutBlock.  Ours: the same frame (frag_depth_out) with gl_FragCoord.z (op2559 #1, the FRAGZW form of fs_pos) clamped to [0, 1], as for SV_Depth. */
static void frag_psuav_late(struct ctx *c)
{
   if (c->fdepth_set)
      return;                                      /* the shader writes SV_Depth itself: that frame tests after the body already */
   if ((c->nslots || c->slot_base) && (agx3_opts.gg_mask & AGX3_GG_OITCHAIN)) {
      /* OITCHAIN part B (OITB-DECODE B2): a program that reads pos.z has it as the noperspective varying VAR31.x (ZONLYPIPE lower_zpos_ps; the vertex stage exports z / w there): that value is the late frame's depth (clamped in frag_depth_out) */
      for (unsigned k = 0; k < c->nslots; k++)
         if (c->slot_loc[k] == VARYING_SLOT_VAR0 + 31 && c->slot_comp[k] == 0) {
            c->fdepth = (struct val){.k = VK_REG, .v = c->slot_vreg[k]};
            c->fdepth_set = true;
            return;
         }
   }
   if (c->nslots || c->slot_base) {
      unsup(c, "a pixel UAV store without [earlydepthstencil] in a program with interpolated inputs (the late depth frame needs gl_FragCoord.z, which Apple puts in a varying slot of its own: oracle f_zv)");
      return;
   }
   unsigned d = agx3_new_vreg(c->f);
   EMIT(c, 2559, OP_D(d), OP_I(0), OP_I(1));
   c->fdepth = (struct val){.k = VK_REG, .v = d};
   c->fdepth_set = true;
}

static bool frag_any_mrt_blend(void)
{
   for (unsigned t = 0; t < AGX3_MAX_RT; t++)
      if (mrt_blends(t))
         return true;
   return false;
}

/* MSCOLOR4: a blend on a target above 0 (the independent-blend multisample forms stay refused) */
static bool frag_upper_mrt_blend(void)
{
   for (unsigned t = 1; t < AGX3_MAX_RT; t++)
      if (mrt_blends(t))
         return true;
   return false;
}

/* MSLOOP4: does the program read the sample index (it is then a sample-frequency program: its whole body runs per sample)? */
static bool frag_msl_sample_dep(nir_shader *nir)
{
   /* only a LIVE read of SV_SampleIndex counts (dxil-spirv sets uses_sample_shading for a declared but unused SV_SampleIndex, Wine ps_unused_sample_index: pixel frequency); a sample-interpolated SV_Position is not
    * told apart by the front end (it arrives as load_pixel_coord + 0.5), so such a program is hoisted (Wine ps_sample passes its >= 1024 clause) */
   nir_foreach_function_impl(impl, nir)
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block)
            if (instr->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_sample_id && !list_is_empty(&nir_instr_as_intrinsic(instr)->def.uses))
               return true;
   return false;
}

static bool frag_msl_wanted(struct ctx *c, nir_shader *nir, bool *dep)
{
   *dep = false;
   if (!(agx3_opts.gg_mask & AGX3_GG_MSLOOP4) || agx3_opts.ms != 4 || agx3_opts.smask || agx3_opts.ps_uav_early || agx3_opts.mrt_blend || c->blend_on || c->blend_tile || c->tex_on || (agx3_opts.frag_tail && !c->ps_gentex))
      return false;
   if (nir->info.outputs_written & (BITFIELD64_BIT(FRAG_RESULT_DEPTH) | BITFIELD64_BIT(FRAG_RESULT_STENCIL) | BITFIELD64_BIT(FRAG_RESULT_SAMPLE_MASK)))
      return false;
   if (frag_discards(nir))
      return false;
   *dep = frag_msl_sample_dep(nir);
   return *dep || agx3_opts.ps_uav_side;
}

/* MSLOOP4 (opt-in bit; oracle atom_s4 / satom_s4 / scol_s4 = ./scratch/h-artifacts/m2/agx-msaa-dec202/oracle, capture g10_ms4_psatom; MSLOOP4-DECODE.md): at 4 samples Apple's pixel program with a UAV store or with SV_SampleIndex runs a loop
 * over the four samples.  Per iteration (Apple's registers R4L = bit, R6 = counter):
 *   top:  rld16 cv = SR_CVGINFO; a = cv & 0xff; s = a & bit; FLAG = (s != 0); op603 FLAG #1 + op482 skip        the lanes that cover sample i
 *         [body (a program with the sample index: all of it; else nothing here) ] [late depth frame] rld cv2; s2 = cv2 & bit; colour store with the select s2
 *   skip: op597 #1; bit <<= 1; counter += 1; FLAG = (counter == 4); op599 FLAG #2; op478 top; op597 #2; pixrel #0x200
 * Apple's loop has NO op602 FLAGTRUE push (the loop nest is only the break / pop amount 2): our IR keeps one (agx3c_cf, the register allocator and the validators model the loop by it) and it is dropped behind the last
 * pass (agx3_msl_elide_push).  Apple keeps the compare flags of the top live across the body (FLAG0 / FLAG1); ours writes one flag right in front of each reader (the validator's discipline).
 * A pixel-frequency program (no sample index) runs its body ONCE before the frame ("hoist": D3D11 runs a pixel-frequency shader once per pixel, Metal has no such program), a sample-frequency one inside it. */
#define AGX3_MSL_ELIDE (1ull << 62)

static void frag_msl_open(struct ctx *c)
{
   c->msl_open = true;
   c->msl_bit = agx3_new_vreg(c->f);
   c->msl_cnt = agx3_new_vreg(c->f);
   if (c->msl_depth) {
      /* the late depth frame's value (the interpolated z clamped to [0, 1], frag_depth_out's chain) */
      frag_psuav_late(c);
      if (c->failed)
         return;
      struct val zero = {.k = VK_CONST, .v = 0}, one = {.k = VK_CONST, .v = 0x3f800000u};
      unsigned z, lo, hi;
      gather(c, &c->fdepth, 1, &z);
      gather(c, &zero, 1, &lo);
      gather(c, &one, 1, &hi);
      if (c->failed)
         return;
      unsigned zm = agx3_new_vreg(c->f);
      c->msl_zc = agx3_new_vreg(c->f);
      EMIT(c, 10605, OP_D(zm), OP_I(0), OP_I(7), OP_S(z), OP_I(0), OP_S(lo), OP_I(0), OP_S(z), OP_I(0), OP_S(lo), OP_I(0));
      EMIT(c, 10605, OP_D(c->msl_zc), OP_I(0), OP_I(3), OP_S(zm), OP_I(0), OP_S(hi), OP_I(0), OP_S(zm), OP_I(0), OP_S(hi), OP_I(0));
      c->msl_m = agx3_new_vreg(c->f);
      c->fdepth_set = false;      /* the frame is ours: the 1x depth epilogue must not run */
      c->f->ps_depth = false;
   }
   EMIT(c, 12716, OP_DL(c->msl_bit), OP_I(0), OP_I(1));
   EMIT(c, 574, OP_D(c->msl_cnt), OP_I(0));
   if (!c->ps_pixwait) {
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
      c->ps_pixwait = true;
   }
   EMIT(c, 14764, OP_I(0), OP_I(2), OP_I(c->msl_depth ? 0xd : 0xc));
   EMIT(c, 602, OP_I(AGX3_MSL_ELIDE), OP_FTRUE(), OP_I(2));
   c->msl_lab_top = c->nlabel++;
   c->msl_lab_skip = c->nlabel++;
   EMIT(c, AGX3_ID_LABEL, OP_L(c->msl_lab_top));
   unsigned cv = agx3_new_vreg(c->f), a = agx3_new_vreg(c->f), s = agx3_new_vreg(c->f);
   EMIT(c, 14981, OP_DL(cv), OP_I(0), OP_SR(SR_CVGINFO), OP_I(0));
   EMIT(c, 454, OP_DL(a), OP_I(0), OP_SL(cv), OP_I(0), OP_I(0xff));
   EMIT(c, 456, OP_DL(s), OP_I(0), OP_SL(a), OP_I(0), OP_SL(c->msl_bit), OP_I(0));
   EMIT(c, 11172, OP_F(0), OP_I(0), OP_I(0xc), OP_SL(s), OP_I(0), OP_I(0));
   EMIT(c, 603, OP_I(0), OP_F(0), OP_I(1));
   EMIT(c, 482, OP_I(0), OP_L(c->msl_lab_skip));
   c->loop_level++;
}

/* the late depth frame of a pixel UAV program inside the loop (atom_s4 0xea .. 0x152): the mask word = (coverage byte & bit) + coverage byte, the clamped z, one op622 with no wait of its own (the loop's pixwait #0xd covers it) */
static void frag_msl_depth_frame(struct ctx *c)
{
   unsigned t = agx3_new_vreg(c->f), a = agx3_new_vreg(c->f), s = agx3_new_vreg(c->f), b = agx3_new_vreg(c->f);
   EMIT(c, 14981, OP_DL(t), OP_I(0), OP_SR(SR_CVGINFO), OP_I(0));
   EMIT(c, 454, OP_DL(a), OP_I(0), OP_SL(t), OP_I(0), OP_I(0xff));
   EMIT(c, 456, OP_DL(s), OP_I(0), OP_SL(a), OP_I(0), OP_SL(c->msl_bit), OP_I(0));
   EMIT(c, 427, OP_DL(b), OP_I(0), OP_SL(t), OP_I(0), OP_I(0xff));
   EMIT(c, 11095, OP_DL(c->msl_m), OP_I(0), OP_SL(s), OP_I(0), OP_SL(b), OP_I(0));
   EMIT(c, 12716, OP_DH(c->msl_m), OP_I(0), OP_I(0xff00));      /* Apple sets this half once in front of the loop; the register allocator does not keep a half of a partly written value across the back edge, so it is written per sample */
   EMIT(c, 612, OP_U(1, 4), OP_I(0), OP_I(0), OP_S(c->msl_zc), OP_I(0));
   EMIT(c, 612, OP_U(0, 4), OP_I(0), OP_I(0), OP_S(c->msl_m), OP_I(0));
   EMIT(c, 622, OP_I(0), OP_U(0, 8), OP_I(0x100010));
}

/* the colour store of the sample: the coverage read again behind the depth frame (it may have killed the sample), selected by the loop's bit; then the loop's tail */
static void frag_msl_store_close(struct ctx *c, const struct agx3_rtfmt *fmt, unsigned P)
{
   unsigned cv = agx3_new_vreg(c->f), s = agx3_new_vreg(c->f);
   EMIT(c, 14981, OP_DL(cv), OP_I(0), OP_SR(SR_CVGINFO), OP_I(0));
   EMIT(c, 456, OP_DL(s), OP_I(0), OP_SL(cv), OP_I(0), OP_SL(c->msl_bit), OP_I(0));
   c->ms_cv = s;
   c->ms_cv_set = true;
   frag_lstcol(c, fmt->lstcol_id, fmt->lstcol_half ? OP_SL(P) : OP_S(P), fmt->lstcol_mask, 0);
   c->nlstcol++;
   EMIT(c, AGX3_ID_LABEL, OP_L(c->msl_lab_skip));
   EMIT(c, 597, OP_I(AGX3_POP_WORD), OP_I(1));
   EMIT(c, 11089, OP_DL(c->msl_bit), OP_I(0), OP_I(0), OP_SL(c->msl_bit), OP_I(0x110));
   EMIT(c, 11079, OP_D(c->msl_cnt), OP_I(0), OP_I(1), OP_S(c->msl_cnt), OP_I(0));
   EMIT(c, 11169, OP_F(0), OP_I(0), OP_I(0xc), OP_S(c->msl_cnt), OP_I(0), OP_I(4));
   EMIT(c, 599, OP_I(0), OP_F(0), OP_I(2));
   EMIT(c, 478, OP_I(0), OP_L(c->msl_lab_top));
   EMIT(c, 597, OP_I(AGX3_POP_WORD), OP_I(2));
   EMIT(c, 14763, OP_I(0), OP_I(0x200));
   c->loop_level--;
   c->msl_open = false;
}

static void frag_epilogue(struct ctx *c, const struct agx3_rtfmt *fmt)
{
   /* PSGAP (UAVCS P2, vkd3d uav-rwstructuredbuffer / uav-rwbuffer: a pixel shader that writes only SV_Target1 with one target bound): D3D leaves a bound target the shader does not write undefined.  Probe form (the MSWM0
    * write-mask-0 program is the Apple form, still to be fitted to the epilogue): outputs of targets that are not bound are dropped, a bound target below the last written one (or the only one) is written with the
    * default (0, 0, 0, 1) like an unwritten component. */
   if (!agx3_opts.rt_mixed && agx3_opts.rt_nbound && c->ftmask) {
      const unsigned keep = (1u << agx3_opts.rt_nbound) - 1u;

      c->ftmask &= keep;
      if (!c->ftmask)
         c->ftmask = 1;
      else
         c->ftmask = (1u << util_last_bit(c->ftmask)) - 1u;
   }
   /* section 19: targets 0..n-1 (oracle mrt2 / mrt3 / mrt5 / mrt6 / mrt8 and the r_mrt4 capture); a gap in the written targets has no oracle program */
   unsigned nt = c->ftmask && !(c->ftmask & (c->ftmask + 1)) ? (unsigned)util_last_bit(c->ftmask) : 0;
   unsigned wm = partial_wmask(fmt);
   if (c->blend_on && (c->ftmask == 1 || c->ftmask == 3))
      nt = 1;
   /* MSCOLOR4 (oracle v_oneonly_s4 / v_zero_s4, x_srcz_s4): a blend that reads no destination channel (dst factor ZERO, no tile read) is, at multisample, the plain multisample program with the source arithmetic: no
    * per-group wrapper, the one store is the coverage form.  Lifted behind BLENDAPL for one target (no independent blend, no write-mask path handled by the masked epilogue). */
   const bool bl_nodst = (agx3_opts.gg_mask & AGX3_GG_BLENDAPL) && c->blend_on && !c->blend_tile && !agx3_opts.mrt_blend && !frag_upper_mrt_blend();
   if (agx3_opts.ms && (agx3_opts.gg_mask & AGX3_GG_BLENDAPL) && !bl_nodst && (c->blend_on || c->blend_tile || frag_any_mrt_blend())) {
      if (frag_blend_ms_ok(c, fmt, nt, wm)) {
         frag_blend_ms(c, fmt);      /* MSCOLOR5: the per-colour-group wrapper of a destination-reading blend at 4x */
         return;
      }
      unsup(c, "MSCOLOR5 (BLENDAPL): blending at multisample (%u) that reads the destination: Apple's per-colour-group wrapper is built for one rgba8 / bgra8 unorm target at 4 samples without a texture sample, discard, depth output, write mask, independent blend or UAV (oracle v_*_s4); see MSCOLOR5.md", agx3_opts.ms);
      return;
   }
   if (agx3_opts.ms && (c->fdepth_set || (c->f->ps_discard && !c->ftmask) || (c->blend_on && !agx3_opts.mrt_blend && !bl_nodst) || c->blend_tile || (agx3_opts.ps_uav_side && !c->msl) || (bl_nodst ? frag_upper_mrt_blend() : frag_any_mrt_blend()) || (wm && fmt->pack == AGX3_PK_INT) || c->ftmask > 0xfu)) {
      unsup(c, "a multisample (%u) pixel program with depth / discard / blending / an integer write mask / mixed target formats / more than four targets / UAV stores (MSCOLOR2: the plain and masked colour stores of up to four rgba8 targets have oracle forms)", agx3_opts.ms);
      return;
   }
   if (c->msl) {
      /* MSLOOP4: the plain single rgba8 target only (oracle atom_s4 / scol_s4); the frame was opened in front of the body (a program with the sample index) or opens here */
      if (nt != 1 || wm || fmt->pack != AGX3_PK_PAIRS || fmt->lstcol_id != 13971 || agx3_opts.rt_mixed || agx3_opts.rt_alpha || c->blend_on || c->ftmask != 1) {
         unsup(c, "MSLOOP4: a 4x loop frame program has one plain rgba8 target (oracle atom_s4 / scol_s4)");
         return;
      }
      if (!c->msl_open)
         frag_msl_open(c);
      if (c->failed)
         return;
      if (c->msl_depth)
         frag_msl_depth_frame(c);
   } else {
   if (agx3_opts.ps_uav_side && !agx3_opts.ps_uav_early)
      frag_psuav_late(c);
   frag_depth_out(c, c->ftmask != 0);
   if (c->failed || (c->fdepth_set && !c->ftmask))
      return;
   }
   if (!c->msl) {
   if (!c->ftmask && agx3_opts.ps_uav_side && agx3_opts.ps_uav_early) {
      EMIT(c, 14763, OP_I(0), OP_I(0x200));      /* oracle fs_store_nce / fs_atomret_e: an early-test program without colour output ends with pixrel #0x200 */
      return;
   }
   if (!c->ftmask && !c->fdepth_set && c->f->ps_discard) {
      /* section 19: a discard-only program (Apple's DepthViewerPS, corpus O): the frame's pixrel is #0x201 and nothing follows (no lstcol, no #0x20c) */
      c->f->blocks[c->discard_rel_blk].ins[c->discard_rel_ins].ops[1].imm = 0x201;
      return;
   }
   if (agx3_opts.rt_mixed) {
      frag_epilogue_mixed(c);
      return;
   }
   }
   if (agx3_opts.rt_alpha && (c->ftmask & 1)) {
      /* round 21a, A8 on the r8 storage: the stored channel is the pixel's alpha; components 1..3 keep their values so the alpha factors (SRC_ALPHA, SRC1_ALPHA) read alpha as before */
      if (!c->fout[0][3].set) {
         unsup(c, "an A8_UNORM target and a pixel shader that writes no alpha (SV_Target.w)");
         return;
      }
      c->fout[0][0] = c->fout[0][3];
      if (c->fout[1][3].set)
         c->fout[1][0] = c->fout[1][3];   /* SRC1_COLOR of the alpha channel is SRC1_ALPHA */
   }
   if (wm) {
      if (fmt->pack == AGX3_PK_INT)
         frag_epilogue_int_masked(c, fmt, wm);
      else
         frag_epilogue_masked(c, fmt, wm);
      return;
   }
   if (!nt) {
      unsup(c, "fragment outputs for render targets %#x (targets 0..n-1 written, n <= 8: a target the shader leaves out below the last one has no oracle program)", c->ftmask);
      return;
   }
   if (c->blend_on) {
      if (nt != 1) {
         unsup(c, "blending with several render targets (only render target 0 is blended)");
         return;
      }
      frag_blend_apply(c);
      if (c->failed)
         return;
   }
   for (unsigned t = 0; t < nt; t++)
      for (unsigned k = 0; k < fmt->ncomp; k++)
         if (!c->fout[t][k].set) {
            /* D3D leaves a colour component the shader does not write undefined (a float3 SV_Target on an RGBA8 target): it is stored as the vertex-attribute default, 0 for x y z
             * and 1.0 for w (a contract choice; Apple packs three values with op14567 #0xe there, the fourth byte is not shown by the oracle) */
            c->fout[t][k].set = true;
            c->fout[t][k].v = (struct val){.k = VK_CONST, .v = k == 3 ? 0x3f800000u : 0u};
         }
   if (agx3_opts.frag_uniform_consts)
      frag_collect_uniforms(c);
   if (c->failed)
      return;
   if (nt > 1 && (fmt->ncomp != 4 || fmt->lstcol_id != 13971)) {
      unsup(c, "%u render targets of format %s (the several-target epilogues of the oracle are rgba8: 4-byte targets at tile offset 4 t)", nt, fmt->name);
      return;
   }
   if (fmt->pack != AGX3_PK_PAIRS) {            /* 16-bit float, 32-bit and 10:10:10:2 targets: one target only (the several-target oracle programs are rgba8) */
      if (nt != 1) {
         unsup(c, "several render targets of format %s (only the four-target epilogue of rgba8 formats is captured: r_mrt4)", fmt->name);
         return;
      }
      frag_epilogue_wide(c, fmt);
      return;
   }
   unsigned P[8];
   struct packplan pl[8][2];
   unsigned r8src = 0;
   for (unsigned t = 0; t < nt; t++)
      P[t] = agx3_new_vreg(c->f);
   for (unsigned t = 0; t < nt && !c->failed; t++)
      for (unsigned h = 0; h < fmt->ncomp / 2 && !c->failed; h++)
         frag_plan_pack(c, h + 1, fmt->pack_mode[h], c->fout[t][2 * h].v, c->fout[t][2 * h + 1].v, &pl[t][h]);
   if (fmt->ncomp == 1 && !c->failed) {            /* r8: one source, the single-source pack op10245 into the low half (r_fmt_r8) */
      if (c->fout[0][0].v.k == VK_FF || c->fout[0][0].v.k == VK_FFSEL || c->fout[0][0].v.b) {
         unsup(c, "a boolean / front-facing marker as the r8 colour");
         return;
      }
      gather(c, &c->fout[0][0].v, 1, &r8src);
   }
   if (c->failed)
      return;
   for (unsigned t = nt; t-- > 0;)         /* the captured order (r_mrt4 stores target 3 first) */
      for (unsigned h = 0; h < fmt->ncomp / 2; h++)
         frag_emit_pack(c, P[t], &pl[t][h]);
   if (fmt->ncomp == 1)
      EMIT(c, 10245, OP_DL(P[0]), OP_I(0), OP_I(fmt->pack_mode[0]), OP_S(r8src), OP_I(0));
   if (c->msl) {
      frag_msl_store_close(c, fmt, P[0]);
      return;
   }
   if (!agx3_opts.frag_tail && !c->blend_tile && !c->ps_pixwait)   /* a texture / discard program has its pixwait #1 #0x200 in the template, in front of the sample / the coverage block; a blending one has it at the start */
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
   if (nt == 1) {
      EMIT(c, 14764, OP_I(0), OP_I(2), OP_I(c->blend_tile ? 0x4 : 0xc));
      frag_lstcol(c, fmt->lstcol_id, fmt->lstcol_half ? OP_SL(P[0]) : OP_S(P[0]), fmt->lstcol_mask, 0);
      c->nlstcol++;
      EMIT(c, 14763, OP_I(0), OP_I(0x20c));
      return;
   }
   /* several targets (r_mrt4, E23.5; section 19 oracle mrt2 / mrt3 / mrt5 / mrt6 / mrt8): the selector operand of lstcol = 4 x target, highest target first. Targets 3 and up are stored together
    * behind one pixel-order wait #0xc; target 2 behind #0xc0 (released #0xc0), target 1 behind #0x30 (released #0x30); target 0 behind #0xc when no target >= 3 took that wait; then #0x20c. */
#define STORE(t) do { frag_lstcol(c, 13971, OP_S(P[t]), fmt->lstcol_mask, 4 * (t)); c->nlstcol++; } while (0)
   if (agx3_opts.ms) {
      /* MSCOLOR2 (oracle m2 / m4 s4): the several targets wait once for the whole group and are released once: pixwait #2 #0x3c (two targets) / #0xfc (three, four), the stores highest target first, pixrel #0x23c / #0x2fc */
      unsigned grp = nt == 2 ? 0x3c : 0xfc;
      if (nt > 4) {
         unsup(c, "%u render targets at %u samples (the oracle has two and four)", nt, agx3_opts.ms);
         return;
      }
      EMIT(c, 14764, OP_I(0), OP_I(2), OP_I(grp));
      for (unsigned t = nt; t-- > 0;)
         STORE(t);
      EMIT(c, 14763, OP_I(0), OP_I(0x200 | grp));
      return;
   }
   if (nt > 3) {
      EMIT(c, 14764, OP_I(0), OP_I(2), OP_I(0xc));
      for (unsigned t = nt; t-- > 3;)
         STORE(t);
   }
   if (nt > 2) {
      EMIT(c, 14764, OP_I(0), OP_I(2), OP_I(0xc0));
      STORE(2);
      EMIT(c, 14763, OP_I(0), OP_I(0xc0));
   }
   EMIT(c, 14764, OP_I(0), OP_I(2), OP_I(0x30));
   STORE(1);
   EMIT(c, 14763, OP_I(0), OP_I(0x30));
   if (nt <= 3)
      EMIT(c, 14764, OP_I(0), OP_I(2), OP_I(0xc));
   STORE(0);
   EMIT(c, 14763, OP_I(0), OP_I(0x20c));
#undef STORE
}


/* ---------------------------------------------------------------- E1: compute textures (CAPTURE-G-COMPILER.md section 10, agx3_binding.h AGX3_CS_*) ----------------------------------------------------------------
 * Texture.Load (txf, lod 0) = op16349 (only .x read) / op16445 (quad); SampleLevel (txl, constant integer lod) = op15677 (quad); RWTexture store = op11840 with the 8-word window; RWTexture read =
 * the Load form through the TEXTURE pair, behind the two image fences of Apple's read_write kernels (oracle k7). Coordinates / values are staged with `copy U<n>/4 <- R` (op612); the wait pass
 * gives the copies and the texture instructions their tokens (agx3_waits.c). Everything else is refused: arrays, 1-D / 3-D / cube, offsets, gathers, non-float results, atomics. */
/* CAPIMPL2 (AGX3_GG_CAPIMPL; oracle ./scratch/bindlim/oracle/out-vtex, captures g4_vtex_1 / _vb / _lod): a vertex program samples with the pixel / compute forms: texture operand = dense element of U0/8,
 * sampler operand = dense element of U2/8, coordinates staged in U0/8 / U2/8; the Load names sampler element n = the number of samplers (the vertex stage has no default sampler slot) */
bool agx3_vert_samples(nir_shader *nir)
{
   nir_foreach_function_impl(impl, nir)
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block)
            if (instr->type == nir_instr_type_tex)
               return true;
   return false;
}
static void vs_tex_scan(struct ctx *c)
{
   c->vtex = true;
   c->u_tex = 0;
   c->u_smp = 2;
   c->load_smp = agx3_opts.bl_nsmp;
}

static void cs_tex_scan(struct ctx *c)
{
   bool tex = false, img = false;
   nir_foreach_block(block, c->impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_tex)
            tex = true;
         else if (instr->type == nir_instr_type_intrinsic) {
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic == nir_intrinsic_image_deref_load)
               tex = true;
            else if ((agx3_opts.gg_mask & AGX3_GG_CSIMGATOM) && (in->intrinsic == nir_intrinsic_image_deref_atomic || in->intrinsic == nir_intrinsic_image_deref_atomic_swap))
               tex = true;       /* UAVATOM1: the atomics address the texture-state pair (oracle k_add: table U0/8), not the image pair */
            else if (in->intrinsic == nir_intrinsic_image_deref_store || in->intrinsic == nir_intrinsic_image_deref_atomic || in->intrinsic == nir_intrinsic_image_deref_atomic_swap) {
               img = true;
               c->cs_imgstore = true;
            }
         }
      }
   }
   /* the sampler operand of a Load names the element AFTER the kernel's samplers (137 oracle programs: 0 / 1 / 2 / 3 samplers -> index 0 / 1 / 2 / 3, section 10): Apple appends a sampler
    * state for the reads; the UMD must put one there (agx3c_result.load_sampler) */
   nir_foreach_variable_with_modes(var, c->impl->function->shader, nir_var_uniform)
      if (var->data.descriptor_set == 2 && var->data.binding + 1 > c->load_smp)
         c->load_smp = var->data.binding + 1;
   c->cs_texread = tex;
   unsigned n = 0;
   if (tex) { c->cs_pairs |= AGX3_CS_PAIR_TEX; c->u_tex = 2 * n++; }
   if (img) { c->cs_pairs |= AGX3_CS_PAIR_IMG; c->u_img = 2 * n++; }
   if (tex || img) { c->cs_pairs |= AGX3_CS_PAIR_SMP; c->u_smp = 2 * n++; }
   c->slot0 = n;
}

/* BINDLIM (AGX3_GG_BINDLIM): the graphics stages index the texture-state and sampler arrays densely, in ascending register order (oracle ./scratch/bindlim/oracle: t0 t16 t31 t64 t127 -> 0..4,
 * s0 s7 s15 -> 0..2; one texture at t16 or t127 compiles to the code of t0, BINDLIM.md); the UMD gathers the arrays by agx3_opts.bl_tex_reg / bl_smp_reg */
static void bindlim_scan(nir_shader *nir)
{
   bool t[128] = {false}, s[16] = {false};
   agx3_opts.bl_ntex = agx3_opts.bl_nsmp = 0;
   nir_foreach_variable_with_modes(var, nir, nir_var_uniform) {
      const struct glsl_type *ty = glsl_without_array(var->type);
      if (var->data.descriptor_set != 0)
         continue;
      if (glsl_type_is_bare_sampler(ty) && var->data.binding < 16)
         s[var->data.binding] = true;
      else if (glsl_type_is_texture(ty) && var->data.binding < 128)
         t[var->data.binding] = true;
   }
   for (unsigned r = 0; r < 128; r++)
      if (t[r])
         agx3_opts.bl_tex_reg[agx3_opts.bl_ntex++] = (unsigned char)r;
   for (unsigned r = 0; r < 16; r++)
      if (s[r])
         agx3_opts.bl_smp_reg[agx3_opts.bl_nsmp++] = (unsigned char)r;
}
static bool bindlim_dense(unsigned set, unsigned reg, unsigned *idx)
{
   const unsigned n = set == 1 ? agx3_opts.bl_ntex : agx3_opts.bl_nsmp;
   const unsigned char *m = set == 1 ? agx3_opts.bl_tex_reg : agx3_opts.bl_smp_reg;
   for (unsigned k = 0; k < n; k++)
      if (m[k] == reg) {
         *idx = k;
         return true;
      }
   return false;
}

/* the element index of a texture / image / sampler variable (descriptor set 1 = texture index space, 2 = sampler index space: agx3c_dxil.c compact mode) */
static bool res_index(struct ctx *c, nir_src *src, unsigned set, unsigned lim, unsigned *idx)
{
   nir_deref_instr *d = nir_src_as_deref(*src);
   if (!d || d->deref_type != nir_deref_type_var) {
      unsup(c, "an array of textures / images / samplers (descriptor arrays are not in the compute binding contract)");
      return false;
   }
   nir_variable *v = d->var;
   const unsigned kind = set;               /* 1 texture, 2 sampler (the pixel path below reuses `set` for the descriptor set) */
   if ((c->frag || c->vtex) && v->data.descriptor_set == 0)
      set = v->data.descriptor_set;          /* pixel: the non-compact binding (set 0, binding = t / s register) */
   if (v->data.descriptor_set != set) {
      unsup(c, "texture / image / sampler variable in descriptor set %u (the compute binding contract needs the compact slot mode: agx3c_key.compact_slots)", v->data.descriptor_set);
      return false;
   }
   if (set == 1 && lim < 128)
      lim = 128;
   if ((c->frag || c->vert) && v->data.descriptor_set == 0) {
      if (kind == 2 && v->data.binding >= 16) {
         *idx = c->vtex ? agx3_opts.bl_nsmp : agx3_opts.bl_nsmp + 1;        /* the front end's sampler of a Load (not a D3D register): the Load names the implicit Load sampler anyway (vertex: no default slot, g4_vtex_lod) */
         return true;
      }
      if (!bindlim_dense(kind, v->data.binding, idx)) {
         unsup(c, "%s register %u is not in the program's dense map (BINDLIM)", kind == 1 ? "texture" : "sampler", v->data.binding);
         return false;
      }
      return true;
   }                               /* GG2SPEC B.2 item 8: the texture index operand is 16 bits wide (decoder: probes/tex), D3D11's 128 SRVs */
   if (v->data.binding >= lim) {
      unsup(c, "%s index %u (the fitted encodings take texture indices below 8 and sampler indices below 16)", set == 1 ? "texture" : "sampler", v->data.binding);
      return false;
   }
   *idx = v->data.binding;
   return true;
}

/* stage `n` values into consecutive uniform words starting at U<w> (op612 copy U<w+k>/4 <- R; the wait pass adds the waits of the sources and the staging token) */
static void stage_u(struct ctx *c, const struct val *v, unsigned n, const unsigned *word, unsigned w)
{
   unsigned r[8];
   gather(c, v, n, r);
   for (unsigned k = 0; k < n && !c->failed; k++)
      EMIT(c, 612, OP_U(w + word[k], 4), OP_I(0), OP_I(0), OP_S(r[k]), OP_I(0));
}

/* The coordinate window of a texture instruction.  Compute: U0/8 and U2/8 alternately (INTEGRATION.md 015: U16.. failed on hardware, Apple's U0 passed).  Pixel (general texture path): U0/8 and U2/8 alternately, the words Apple stages every pixel
 * sample's coordinates in (oracle: tx2_ps / txc_ps / txl_ps of win/apps/d3d12tri/scenes, and the captured fs_tex template itself: `U0/4, U1/4 <- coordinates`, then the sample with the window U0/8);
 * the texture / sampler operands U0/8, U2/8 name the descriptor arrays, they do not read these words.  U16.. of a pixel program is not a usable window (hardware run M2-PREP 48: every
 * general-path scene sampled black).  A program that reads the blend constant (U3..U6) keeps U0/8 only. */
static unsigned next_coord_window(struct ctx *c)
{
   if (c->ps_img && !agx3_opts.ps_img_cbv)
      return 2 * (c->ucoord_next++ % 4);          /* G7IMPLB2 (g7_psuav_r32u_ld / _r32s_early C): a program with no CBV and no UAV buffer stages the read at U0/8 */
   if (c->ps_img)
      return 8 + 2 * (c->ucoord_next++ % 4);     /* CAPIMPL5: Apple stages a RW read at U8/8 (fs_pst), behind the four descriptor pairs */
   /* P9HANG.md round 2 (AGX3_TEX8_WIN): a window of its own for every sample, Apple's choice in every oracle pixel program (k8: U0/8 .. U14/8, kx8: .. U30/8, dep8 / dep16: a new window
    * even for a sample that depends on the previous one): U0..U15 (AGX3_TEX8_WIN32: U0..U31); a program that reads a CBV skips U4..U7 (its pointers U4/8, U6/8: our conservative
    * reading, Apple's kx8 stages over them).  The SampleGrad window U0/32 is not moved.  The units are 2-word
    * windows; a /16 window takes the even unit and the next one (U0, U8, U12, U16 ..).  Past the last window they are re-used in turn: the wait pass makes a staging copy into a window that a
    * pending sample still reads wait for it. */
   if (c->ps_gentex && !c->blend_const && (c->tex8 & AGX3_TEX8_WIN)) {
      /* P9HANG.md round 3: the skip of U4..U7 only with AGX3_TEX8_CBVSKIP (staging and uniform words are different storage); WIN64: 32 windows (U0..U63) */
      return agx3_tex8_window(c->tex8, c->ps_reads_cbv, c->ucoord_next++);
   }
   if (c->ps_gentex)
      return AGX3_PS_UWIN_COORD0 + 2 * (c->ucoord_next++ % (c->blend_const ? 1u : AGX3_PS_UWIN_NCOORD));
   return AGX3_CS_UWIN_COORD0 + 2 * (c->ucoord_next++ % AGX3_CS_UWIN_NCOORD);
}

/* Load through the texture pair: 16349 when only .x is read, else the quad 16445; the result values are set on `def` */
static void emit_tex_load(struct ctx *c, nir_def *def, nir_def *coord, unsigned tidx)
{
   static const unsigned w01[2] = {0, 1};
   struct val cv[2] = {*valp(c, coord, 0), *valp(c, coord, 1)};
   for (unsigned k = 0; k < 2; k++)
      if (cv[k].k == VK_NONE || cv[k].b) {
         unsup(c, "texture coordinate without a register value");
         return;
      }
   unsigned w = next_coord_window(c);
   stage_u(c, cv, 2, w01, w);
   if (c->failed)
      return;
   nir_component_mask_t used = nir_def_components_read(def);
   if (used == 1) {
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, 16349, OP_D(d), OP_I(0), OP_I(0x800000002904ull), OP_I(0), OP_I(0), OP_U(c->u_tex, 8), OP_I(0), OP_I(tidx), OP_U(c->u_smp, 8), OP_I(0), OP_I(c->load_smp), OP_U(w, 8), OP_I(0x10));
      *valp(c, def, 0) = (struct val){.k = VK_REG, .v = d};
      return;
   }
   unsigned q = new_tuple(c, 4);
   EMIT(c, 16445, OP_DT(q, 4), OP_I(0), OP_I(0x80000001e904ull), OP_I(0), OP_I(0), OP_U(c->u_tex, 8), OP_I(0), OP_I(tidx), OP_U(c->u_smp, 8), OP_I(0), OP_I(c->load_smp), OP_U(w, 8), OP_I(0x10));
   for (unsigned k = 0; k < 4; k++)
      *valp(c, def, k) = (struct val){.k = VK_REG, .v = q, .tup = 1, .comp = k};
}

/* section 15 item 5 (AGX3C_ARRAY_CLAMP=1 only): Load of a 2-D array texture in Apple's shape (oracle s13 h1): the layer is clamped with the words of one pointer-table slot behind the buffers
 * (binding class 7; agx3_binding.h AGX3_CS_ARR_*: U<a> = AGX3_CS_ARR_XWORD, U<a+1> = AGX3_CS_ARR_LAYER_MAX, the HYPOTHESIS of section 14.4):
 *   l' = op12300 (l <u U<a>) ? l : U<a>           Apple's exact form (umin; the clamp keeps the 16-bit pack in range)
 *   x' = op12300 (l >u U<a+1>) ? U<a> : x          (Apple: op12501 straight into the staging word, U<a+1> a 16-bit half; ours goes through R and op612 with a 32-bit U<a+1>: both forms
 *                                                   have byte-exact rows of their own, the op12501 high-half form 2 rows only)
 *   window /16 [x', y, -, pack(l'.L, #0x4)], op16445 control #0x80008001e904 (the 2-D Load control with bit 31 = array, 2 gpudb rows).
 * Unproven on the M5: the two values (section 15 gate e) and that U<a> as x makes the hardware return 0. */
static void emit_tex_load_array(struct ctx *c, nir_tex_instr *tex)
{
   nir_def *coord = NULL;
   unsigned tidx = 0;
   for (unsigned k = 0; k < tex->num_srcs; k++) {
      nir_tex_src *ts = &tex->src[k];
      if (ts->src_type == nir_tex_src_coord)
         coord = ts->src.ssa;
      else if (ts->src_type == nir_tex_src_texture_deref) {
         if (!res_index(c, &ts->src, 1, 8, &tidx))
            return;
      } else if (ts->src_type == nir_tex_src_lod) {
         if (!nir_src_is_const(ts->src) || nir_src_as_uint(ts->src) != 0) {
            unsup(c, "Load of a 2-D array texture at a mip level other than 0");
            return;
         }
      } else if (ts->src_type != nir_tex_src_sampler_deref) {
         unsup(c, "Load of a 2-D array texture with source %d", (int)ts->src_type);
         return;
      }
   }
   if (!coord) {
      unsup(c, "texture instruction without coordinate");
      return;
   }
   struct val cv[3] = {*valp(c, coord, 0), *valp(c, coord, 1), *valp(c, coord, 2)};
   for (unsigned k = 0; k < 3; k++)
      if (cv[k].k == VK_NONE || cv[k].b) {
         unsup(c, "texture coordinate without a register value");
         return;
      }
   unsigned rx, rl;
   gather(c, &cv[0], 1, &rx);
   gather(c, &cv[2], 1, &rl);
   const struct agx3_op ux = {.kind = OPK_UNI, .v = 0, .off = 3, .imm = 4}, ul = {.kind = OPK_UNI, .v = 0, .off = 4, .imm = 4};
   unsigned lc = agx3_new_vreg(c->f), xc = agx3_new_vreg(c->f);
   EMIT(c, 12300, OP_D(lc), OP_I(0), OP_I(0x9), OP_S(rl), OP_I(0), ux, OP_I(0), OP_S(rl), OP_I(0), ux, OP_I(0));
   EMIT(c, 12300, OP_D(xc), OP_I(0), OP_I(0xa), OP_S(rl), OP_I(0), ul, OP_I(0), ux, OP_I(0), OP_S(rx), OP_I(0));
   c->f->arr_words = true;
   if (c->ucoord_next & 1)
      c->ucoord_next++;
   unsigned w = next_coord_window(c);
   c->ucoord_next++;
   static const unsigned w01[2] = {0, 1};
   struct val sv[2] = {{.k = VK_REG, .v = xc}, cv[1]};
   stage_u(c, sv, 2, w01, w);
   if (c->failed)
      return;
   EMIT(c, 14741, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(0x4), OP_SL(lc), OP_I(0), OP_I(0), OP_I(0));
   unsigned q = new_tuple(c, 4);
   EMIT(c, 16445, OP_DT(q, 4), OP_I(0), OP_I(0x80008001e904ull), OP_I(0), OP_I(0), OP_U(c->u_tex, 8), OP_I(0), OP_I(tidx), OP_U(c->u_smp, 8), OP_I(0), OP_I(c->load_smp), OP_U(w, 16), OP_I(0x10));
   for (unsigned k = 0; k < 4; k++)
      *valp(c, &tex->def, k) = (struct val){.k = VK_REG, .v = q, .tup = 1, .comp = k};
}

/* section 19: SampleBias / SampleGrad of a 2-D float texture in a pixel program (oracle ps_bias / ps_biascb / ps_grad / ps_gradk, capg_rows_samp.tsv):
 *   constant bias:  op15677 #0x21e884, operand 4 = the bias in 1/64 steps as a 12-bit two's complement (-0.5 -> #0xfe0, 4.0 -> #0x100 of g_r_tex9), window U<w>/8
 *   register bias:  op15693 #0x21e884, operand 3 = U<n>/2, a staged word holding pack(f16(bias), #0x102) (Apple: op1038 + op14723 #0x102 in the preamble, the word U6); here the bias word is word 3
 *                   of a /16 window (op14741 U<w+3>/4 <- pack(h.L, #0x102), the register-lod staging of SampleLevel), the window operand U<w>/8
 *   gradients:      op15677 #0x21ea84, window U0/32: u, v at U0 / U1, ddx.u U4, ddy.u U5, ddx.v U6, ddy.v U7 (U2 / U3 not written) */
/* TEXFORMS2 GRADWIN (TEXFORMS2-DECODE D, oracle gradcb2: a second gradient sample of a program takes the window U8/32): can the /32 gradient window sit at U8..U15?  Not with RW textures,
 * and not when the program reads a constant buffer b2..b5 (pointer pairs U8/8..U14/8) or one through a non-constant index */
static bool gradwin_ok(struct ctx *c)
{
   if (!c->frag || c->ps_img || agx3_opts.frag_uniform_consts)
      return false;
   nir_foreach_block(block, c->impl)
      nir_foreach_instr(instr, block)
      {
         if (instr->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_ubo)
            continue;
         nir_src *bs = &nir_instr_as_intrinsic(instr)->src[0];
         if (!nir_src_is_const(*bs))
            return false;
         const unsigned bind = nir_src_as_uint(*bs);
         if (bind == AGX3_PS_TSTATE_UBO || bind == AGX3_PS_IMGST_UBO)
            continue;
         const unsigned u = 2 * AGX3_PS_CBV_BUFFER_SLOT(bind);
         if (u + 2 > 8 && u < 16)
            return false;
      }
   return true;
}

static void isel_tex_bias_grad(struct ctx *c, nir_tex_instr *tex)
{
   nir_def *coord = NULL, *bias = NULL, *dx = NULL, *dy = NULL;
   unsigned tidx = 0, sidx = 0;
   bool have_t = false, have_s = false;
   if (tex->sampler_dim != GLSL_SAMPLER_DIM_2D || tex->is_array || tex->is_shadow || tex->coord_components != 2 || tex->dest_type != nir_type_float32) {
      unsup(c, "SampleBias / SampleGrad of a texture that is not a 2-D float one (no oracle program)");
      return;
   }
   for (unsigned k = 0; k < tex->num_srcs; k++) {
      nir_tex_src *ts = &tex->src[k];
      switch (ts->src_type) {
      case nir_tex_src_coord: coord = ts->src.ssa; break;
      case nir_tex_src_texture_deref: if (!res_index(c, &ts->src, 1, 8, &tidx)) return; have_t = true; break;
      case nir_tex_src_sampler_deref: if (!res_index(c, &ts->src, 2, 16, &sidx)) return; have_s = true; break;
      case nir_tex_src_bias: bias = ts->src.ssa; break;
      case nir_tex_src_ddx: dx = ts->src.ssa; break;
      case nir_tex_src_ddy: dy = ts->src.ssa; break;
      default:
         unsup(c, "SampleBias / SampleGrad source %d (offsets, min-lod clamps are not modelled)", (int)ts->src_type);
         return;
      }
   }
   if (!coord || !have_t || !have_s || (tex->op == nir_texop_txb ? !bias : (!dx || !dy))) {
      unsup(c, "SampleBias / SampleGrad without coordinate / texture / sampler / bias / gradients");
      return;
   }
   static const unsigned w01[2] = {0, 1};
   struct val cv[2] = {*valp(c, coord, 0), *valp(c, coord, 1)};
   for (unsigned k = 0; k < 2; k++)
      if (cv[k].k == VK_NONE || cv[k].b) {
         unsup(c, "texture coordinate without a register value");
         return;
      }
   unsigned q = new_tuple(c, 4);
   if (tex->op == nir_texop_txb && nir_src_is_const(nir_src_for_ssa(bias))) {
      float b = nir_src_as_float(nir_src_for_ssa(bias));
      /* oracle ps_bk: -0.475 -> #0xfe2 (-30), 0.3 -> #0x13 (19), -16 -> #0xc00, 15.99 -> #0x3ff: round to the nearest 1/64, clamped to [-16, 15.984] (D3D's bias range) */
      int code = (int)lrintf(b * 64.0f);
      if (b != b)
         code = 0;
      code = code < -1024 ? -1024 : code > 1023 ? 1023 : code;
      unsigned w = next_coord_window(c);
      stage_u(c, cv, 2, w01, w);
      if (c->failed)
         return;
      EMIT(c, 15677, OP_DT(q, 4), OP_I(0), OP_I(code ? 0x21e884u : 0x21e804u), OP_I(code ? (unsigned)code & 0xfffu : 0), OP_I(0),      /* bias 0 = the implicit-lod Sample */ OP_U(c->u_tex, 8), OP_I(0), OP_I(tidx), OP_U(c->u_smp, 8), OP_I(0), OP_I(sidx), OP_U(w, 8), OP_I(0x10));
   } else if (tex->op == nir_texop_txb) {
      struct val bv = *valp(c, bias, 0);
      if (bv.k == VK_NONE || bv.b) {
         unsup(c, "texture bias without a register value");
         return;
      }
      if (c->blend_const) {
         unsup(c, "a register-bias sample in a pixel program that reads the blend constant (the /16 window U0..U3 overlaps U3)");
         return;
      }
      if (c->ucoord_next & 1)
         c->ucoord_next++;
      unsigned w = next_coord_window(c);
      c->ucoord_next++;
      unsigned br, h = agx3_new_vreg(c->f);
      gather(c, &bv, 1, &br);
      EMIT(c, 1038, OP_DL(h), OP_I(0), OP_S(br), OP_I(0), OP_I(0x80));
      stage_u(c, cv, 2, w01, w);
      if (c->failed)
         return;
      EMIT(c, 14741, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(0x102), OP_SL(h), OP_I(0), OP_I(0), OP_I(0));
/* TEXFIX: Apple's per-pixel bias form (oracle bvary): the pack word is word 3 of the /16 window, control 0x21e984 (the half operand U<w+3>/2 read the pack's LOW half: no bias) */
         EMIT(c, 15677, OP_DT(q, 4), OP_I(0), OP_I(0x21e984u), OP_I(0), OP_I(0), OP_U(c->u_tex, 8), OP_I(0), OP_I(tidx), OP_U(c->u_smp, 8), OP_I(0), OP_I(sidx), OP_U(w, 16), OP_I(0x10));
   } else {
      const bool gw8 = (c->blend_const || c->ps_reads_cbv) && gradwin_ok(c);      /* GRADWIN: the window moves to U8..U15 (Apple's own placement of a second gradient sample) */
      if ((c->blend_const || c->ps_reads_cbv) && !gw8) {
         unsup(c, "SampleGrad in a pixel program that reads a constant buffer or the blend constant (the /32 gradient window U0..U7 overlaps the CBV pointers U4/8, U6/8 and the blend constant)");
         return;
      }
      const unsigned gbase = gw8 ? 8 : 0;
      struct val g[4] = {*valp(c, dx, 0), *valp(c, dy, 0), *valp(c, dx, 1), *valp(c, dy, 1)};
      static const unsigned wg[4] = {4, 5, 6, 7};
      for (unsigned k = 0; k < 4; k++)
         if (g[k].k == VK_NONE || g[k].b) {
            unsup(c, "texture gradient without a register value");
            return;
         }
      stage_u(c, cv, 2, w01, gbase);
      stage_u(c, g, 4, wg, gbase);
      if (c->failed)
         return;
      c->ucoord_next = 0;
      EMIT(c, 15677, OP_DT(q, 4), OP_I(0), OP_I(0x21ea84u), OP_I(0), OP_I(0), OP_U(c->u_tex, 8), OP_I(0), OP_I(tidx), OP_U(c->u_smp, 8), OP_I(0), OP_I(sidx), OP_U(gbase, 32), OP_I(0x10));
   }
   for (unsigned k = 0; k < 4; k++)
      *valp(c, &tex->def, k) = (struct val){.k = VK_REG, .v = q, .tup = 1, .comp = k};
}

/* ---- GG2SPEC B.1 / B.2 (AGX3_GG_TEXFORMS): texture forms beyond plain 2-D.  Every control word below has an Apple oracle row (probes/tex, capg/tests/capg_rows_gg2.tsv) and a template in
 * native/agx3c_texenc.c; a combination without a row is refused with its control word in the message.  Staging follows the oracle listings:
 *   window /4 [x], /8 [x, y], /16 [x, y, (z), w3], /32 [x, y, -, -, ddx.u, ddy.u, ddx.v, ddy.v]; w3 = op14741 pack of: the f16 lod (#0x102), the f16 min-lod (#0x101), the f32 compare
 *   reference (#0xa), the integer lod of a Load (#0x103), the sample index of a multisampled Load (#0x202c9); the array layer (u16) goes in a half uniform operand (op15693 / 15597 / 16461
 *   operand 3), a constant layer in operand 3 of op15677 (#extra).  Offsets: 4 bits per axis in operand 4, control bit 0. */
/* a scratch uniform word for a half operand / pack source (Apple's oracle kernels keep them at U7..U17 behind the pointer table; ours are far above every window, descriptor pair, pointer-table
 * slot and argument word: U48.., two words per unit, 8 units in turn; the wait pass orders the staging copy against the reader.  UNPROVEN on the M5: P-B1 stop line) */
static unsigned gg_scratch(struct ctx *c) { return 48 + 2 * (c->gg_scr++ & 7); }
static bool gg_is_const(nir_def *d, unsigned comp) { nir_scalar sc = nir_scalar_resolved(d, comp); return nir_scalar_is_const(sc); }
struct gg_src { nir_def *coord, *cmp, *lod, *bias, *dx, *dy, *minlod, *msidx; int offs[3]; bool has_offs; unsigned tidx, sidx; bool have_t, have_s; };

/* does the old code path (byte-identical for every shader that compiled before) handle this instruction? */
static bool gg_old_handles(struct ctx *c, nir_tex_instr *tex)
{
   if (tex->op == nir_texop_lod && c->frag)
      return false;      /* TEXFORMS2 LODQ: CalculateLevelOfDetail has its own op15581 form */
   if (tex->sampler_dim == GLSL_SAMPLER_DIM_2D && !tex->is_shadow && !tex->is_array && tex->coord_components == 2) {
      bool extra = false;
      for (unsigned k = 0; k < tex->num_srcs; k++)
         if (tex->src[k].src_type == nir_tex_src_offset || tex->src[k].src_type == nir_tex_src_min_lod || tex->src[k].src_type == nir_tex_src_comparator || tex->src[k].src_type == nir_tex_src_ms_index)
            extra = true;
      if (extra) return false;
      if (tex->op == nir_texop_txf) {
         for (unsigned k = 0; k < tex->num_srcs; k++)
            if (tex->src[k].src_type == nir_tex_src_lod && !(nir_src_is_const(tex->src[k].src) && nir_src_as_uint(tex->src[k].src) == 0)) return false;
         return true;
      }
      if (tex->op == nir_texop_txb && !c->frag) return false;
      if (tex->op == nir_texop_txd && !c->frag) return false;
      return true;
   }
   if (tex->sampler_dim == GLSL_SAMPLER_DIM_2D && tex->is_array && !tex->is_shadow && tex->coord_components == 3) {
      bool plain = tex->op == nir_texop_txl || (c->frag && tex->op == nir_texop_tex);
      for (unsigned k = 0; k < tex->num_srcs; k++)
         if (tex->src[k].src_type == nir_tex_src_offset || tex->src[k].src_type == nir_tex_src_min_lod || tex->src[k].src_type == nir_tex_src_comparator) plain = false;
      if (plain) return true;
      if (tex->op == nir_texop_txf && agx3_opts.array_clamp && !c->frag) return true;
   }
   return false;
}

static const struct { unsigned op; uint64_t ctl; } gg_forms[] = {
   /* 15677: implicit + offset (fs_impl), register lod + offset, gradients + offset (k_2d), min-LOD (fs_impl), 3-D implicit / register lod / + offset, 1-D implicit, constant array layer, gather compare, gather + offset */
   {15677, 0x21e805}, {15677, 0x21ea05}, {15677, 0x21ea85}, {15677, 0x21ea8c}, {15677, 0x20021e804ull}, {15677, 0x21e80c}, {15677, 0x21ea0c}, {15677, 0x21ea0d}, {15677, 0x21e800}, {15677, 0x4021e804ull}, {15677, 0x1ec24},
   {15677, 0x1e825}, {15677, 0x9e825}, {15677, 0x11e825}, {15677, 0x19e825},
   {15693, 0x21e884}, {15693, 0x20021e884ull}, {15693, 0x4021e800ull}, {15693, 0x4021ea04ull}, {15693, 0x4021ea05ull}, {15693, 0x4021ea84ull}, {15693, 0x4001e824ull},
   {15677, 0x8021ea10ull},      /* SAMPLING3 CUBEARR: cube-array SampleLevel with a register index (oracle cubearr_var2) */
   {15693, 0x4021ea10ull},      /* SAMPDEC4: cube array SampleLevel (g9_cubearr_mip64) */
   {15677, 0x21e810}, {15677, 0x21ea10}, {15677, 0x1e830},      /* GG2B3: plain cube Sample (pixel), SampleLevel, Gather (probes/tex fs_impl, k_cube) */
   {15581, 0x2c04}, {15581, 0x2d04}, {15581, 0x2d05}, {15597, 0x40002d04ull},
   {15581, 0x80002c04ull}, {15581, 0x80002d04ull},      /* ZARRPACK: array SampleCmp / SampleCmpLevelZero, the layer is the pack word U<w+3> (g10_darr_32_m2 programs 2 / 3 on the M5, oracle fs_reg / fs_reg_imp) */
   {15581, 0x2c10}, {15581, 0x2d10},      /* TEXOPS: cube SampleCmp (pixel, implicit) / SampleCmpLevelZero (oracle cube_cmp / cube_cmp_lz; only reached with AGX3_GG_TEXOPS) */
   {15677, 0x21e984},      /* TEXFIX: per-pixel register bias (oracle bvary; only reached with AGX3_GG_TEXFIX) */
   {15677, 0x21e98c}, {15677, 0x21e990}, {15677, 0x21e88c},      /* TEXFORMS2 BIASX (oracle texforms2 b3d_v / bcube_v / b3d_k): 3-D / cube per-pixel bias, 3-D constant bias; only reached for a 3-D / cube bias */
   {15581, 0x1000000002804ull}, {15581, 0x1000000004804ull}, {15581, 0x100000000280cull}, {15581, 0x1000000002810ull}, {15581, 0x100000000480cull}, {15581, 0x1000000004810ull},      /* TEXFORMS2 LODQ (oracle texforms2 lodc / lodu / lod3 / lodcube / lodu3 / loducube): CalculateLevelOfDetail; only reached with AGX3_GG_LODQ */
   {16445, 0x80008001ea04ull}, {16445, 0x80000001ea04ull}, {16445, 0x80000001ea0cull}, {16445, 0x80000001e800ull}, {16445, 0x80000001e808ull}, {16461, 0x80004001ea04ull},
};

/* SAMPDEC4 probe PB: the cube-array SampleLevel / Sample of the g9_cubearr_mip64 capture (op15693 ctl 0x4021ea10: the plain cube SampleLevel sequence + the cube index as the u16 half operand U<n>/2) */
static bool cube_arr_ok(const nir_tex_instr *tex)
{
   return tex->is_array && !tex->is_shadow && tex->op == nir_texop_txl;
}

static void isel_tex_gg(struct ctx *c, nir_tex_instr *tex)
{
   struct gg_src s = {0};
   const bool cube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;
   if (tex->sampler_dim == GLSL_SAMPLER_DIM_BUF || tex->sampler_dim == GLSL_SAMPLER_DIM_RECT) {
      unsup(c, "texture instruction on a buffer / rectangle texture");
      return;
   }
   const bool cube_cmp = cube && tex->is_shadow && !tex->is_array && (tex->op == nir_texop_tex || tex->op == nir_texop_txl);   /* TEXOPS: cube SampleCmp / SampleCmpLevelZero */
   const bool islod = tex->op == nir_texop_lod && c->frag && !tex->is_shadow && !(cube && tex->is_array);      /* TEXFORMS2 LODQ: CalculateLevelOfDetail (Unclamped) */
   const bool biasx = true;      /* TEXFORMS2 BIASX: SampleBias of a 3-D texture / a cube */
   if (cube && !cube_cmp && ((tex->is_array && !(cube_arr_ok(tex))) || tex->is_shadow || !(tex->op == nir_texop_tex || tex->op == nir_texop_txl || tex->op == nir_texop_tg4 || islod || (biasx && tex->op == nir_texop_txb && !tex->is_array)))) {
      unsup(c, "cube texture form without an oracle sequence (cube array, comparison, bias, gradients, Load: GG2B3 has Sample / SampleLevel / Gather of a plain cube)");
      return;
   }
   if (tex->op == nir_texop_txs || tex->op == nir_texop_query_levels || tex->op == nir_texop_texture_samples || (tex->op == nir_texop_lod && !islod)) {
      unsup(c, "texture size / level / sample-count / lod queries (GG2SPEC B.1 size queries: a load of the texture state, GG2B open item)");
      return;
   }
   if (tex->dest_type != nir_type_float32 && !((tex->op == nir_texop_txf || tex->op == nir_texop_txf_ms) && (tex->dest_type == nir_type_uint32 || tex->dest_type == nir_type_int32))) {
      unsup(c, "texture read with a half / non-32-bit result");
      return;
   }
   for (unsigned k = 0; k < tex->num_srcs; k++) {
      nir_tex_src *ts = &tex->src[k];
      switch (ts->src_type) {
      case nir_tex_src_coord: s.coord = ts->src.ssa; break;
      case nir_tex_src_comparator: s.cmp = ts->src.ssa; break;
      case nir_tex_src_lod: s.lod = ts->src.ssa; break;
      case nir_tex_src_bias: s.bias = ts->src.ssa; break;
      case nir_tex_src_ddx: s.dx = ts->src.ssa; break;
      case nir_tex_src_ddy: s.dy = ts->src.ssa; break;
      case nir_tex_src_min_lod: s.minlod = ts->src.ssa; break;
      case nir_tex_src_ms_index: s.msidx = ts->src.ssa; break;
      case nir_tex_src_offset:
         for (unsigned q = 0; q < nir_src_num_components(ts->src) && q < 3; q++)
            if (!gg_is_const(ts->src.ssa, q)) {
               unsup(c, "a texel offset that is not a constant (SM5 gather4_po: the offset is an immediate of the instruction)");
               return;
            }
         s.has_offs = true;
         for (unsigned q = 0; q < nir_src_num_components(ts->src) && q < 3; q++) {
            s.offs[q] = (int)nir_scalar_as_int(nir_scalar_resolved(ts->src.ssa, q));
            if (s.offs[q] < -8 || s.offs[q] > 7) { unsup(c, "texel offset %d outside -8..7", s.offs[q]); return; }
         }
         break;
      case nir_tex_src_texture_deref: if (!res_index(c, &ts->src, 1, 128, &s.tidx)) return; s.have_t = true; break;
      case nir_tex_src_sampler_deref: if (!res_index(c, &ts->src, 2, 16, &s.sidx)) return; s.have_s = true; break;
      default: unsup(c, "texture source %d of a texture form beyond plain 2-D", (int)ts->src_type); return;
      }
   }
   const bool ld = tex->op == nir_texop_txf || tex->op == nir_texop_txf_ms, ms = tex->sampler_dim == GLSL_SAMPLER_DIM_MS, arr = tex->is_array && !islod, g4 = tex->op == nir_texop_tg4, cmp = s.cmp != NULL;
   if (!s.coord || !s.have_t || (!ld && !s.have_s) || (cmp && !tex->is_shadow) || (tex->is_shadow && !cmp)) {
      unsup(c, "texture instruction without coordinate / texture / sampler / comparator");
      return;
   }
   if (c->frag && !c->ps_pixwait) {      /* Apple's `pixwait #1 #0x200` before the first texture instruction of a pixel program */
      if (c->depth || c->loop_level) {
         unsup(c, "the first texture instruction of a pixel shader inside control flow (Apple's pixwait #0x1 #0x200 sits in front of it at the top level)");
         return;
      }
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
      c->ps_pixwait = true;
   }
   const unsigned nco = tex->coord_components - (tex->is_array ? 1 : 0);
   unsigned dim = tex->sampler_dim == GLSL_SAMPLER_DIM_1D ? 0 : tex->sampler_dim == GLSL_SAMPLER_DIM_2D ? 1 : ms ? 2 : cube ? 4 : 3;
   if (nco < 1 || nco > 3 || (dim == 0 && nco != 1) || ((dim == 3 || dim == 4) && nco != 3) || ((dim == 1 || dim == 2) && nco != 2) || (arr && (dim == 3 || dim == 2))) {
      unsup(c, "texture coordinate count %u / array flag for this dimension", nco);
      return;
   }
   bool one2d = false;
   if (dim == 0 && !s.dx) { dim = 1; one2d = true; }      /* ONED2D: Mesa lowers every 1-D texture to 2-D (y = 0); the view state is a 2-D state of height 1 */
   enum { W_NONE, W_LOD, W_MINLOD, W_CMP, W_LDLOD, W_SAMPLE, W_BIAS } w3 = W_NONE;
   bool grad = false, regbias = false, const_layer = false, constbias = false;
   unsigned bias_code = 0;
   unsigned lodmode = 0;
   uint64_t ctl;
   nir_scalar lsc = {0};
   if (arr) lsc = nir_scalar_resolved(s.coord, nco);
   if (cube && ((cmp && !cube_cmp) || s.minlod || (s.bias && !biasx) || s.dx || s.has_offs || s.msidx || (g4 && tex->component))) {
      unsup(c, "cube sample with a comparator / min-LOD / bias / gradients / offset / a gather component beyond x (no oracle sequence)");
      return;
   }
   if (islod && (dim == 0 || one2d || nco < 2)) { unsup(c, "CalculateLevelOfDetail of a 1-D texture (no oracle row)"); return; }
   if (ld) {
      if (cmp || s.minlod || s.bias || s.dx || s.has_offs || g4) { unsup(c, "Texture.Load with a comparator / offset / bias / gradient / min-LOD"); return; }
      if (ms) {
         if (!s.msidx || s.lod) { unsup(c, "multisampled Load without a sample index / with a mip level"); return; }
         w3 = W_SAMPLE;
      } else {
         const bool lod0 = !s.lod || (gg_is_const(s.lod, 0) && nir_scalar_as_uint(nir_scalar_resolved(s.lod, 0)) == 0);
         if (dim == 0) { dim = 1; one2d = true; }      /* SAMPDEC probe E3: every 1-D Load is the 2-D form */
         if (dim == 0 && !lod0) { unsup(c, "1-D Load at a mip level (no oracle row)"); return; }
         (void)lod0;      /* SAMPDEC: Mesa agx lowers 1-D to 2-D (y = 0, nir_lower_tex .lower_1d): the 2-D Load-at-a-register-level row */
         if (dim != 0) { w3 = W_LDLOD; lodmode = 2; }      /* the 2-D / 3-D / array Load with a lod is the register form (a constant lod is staged as a register) */
      }
      ctl = 0x80000001e800ull | (uint64_t)dim << 2 | (uint64_t)lodmode << 8 | (arr ? (w3 == W_LDLOD ? 0x80000000ull : 0x40000000ull) : 0);      /* SAMPLING2 (was probe PH): the array flag of a register-layer Load is bit 31 (oracle ldarr_var / ldarr_var2: 0x80008001e904 / ea04), the layer rides in the window word U3 */
   } else {
      if (s.msidx) { unsup(c, "multisampled texture sampled (only Load reads them)"); return; }
      if (tex->op == nir_texop_txd) {
         if (!s.dx || !s.dy) { unsup(c, "SampleGrad without gradients"); return; }
         grad = true; lodmode = 2;
      } else if (tex->op == nir_texop_txl) {
         if (s.lod && gg_is_const(s.lod, 0) && nir_scalar_as_float(nir_scalar_resolved(s.lod, 0)) == 0.0f && cmp && !g4) lodmode = 1;   /* SampleCmpLevelZero */
         else { lodmode = 2; w3 = W_LOD; }
      } else if (tex->op == nir_texop_txb) {
         if (biasx && s.bias && !arr && !cube && dim == 3 && !s.dx && gg_is_const(s.bias, 0)) {
            /* BIASX (oracle b3d_k: `op15677 ... #0x21e88c, #0xa0` = bias * 64 in operand 3, window U0/16): a constant bias on a volume; 0 is the implicit Sample */
            float bf = nir_scalar_as_float(nir_scalar_resolved(s.bias, 0));
            int code = bf != bf ? 0 : (int)lrintf(bf * 64.0f);
            code = code < -1024 ? -1024 : code > 1023 ? 1023 : code;
            if (code) { constbias = true; bias_code = (unsigned)code & 0xfffu; }
         } else {
            if (!s.bias || gg_is_const(s.bias, 0)) { unsup(c, "SampleBias with a constant bias on a texture shape beyond plain 2-D (no oracle row)"); return; }
            regbias = true;
            if (!arr) { lodmode = 1; w3 = W_BIAS; }      /* TEXFIX: Apple's per-pixel bias, 0x21e984 with the pack #0x102 in word 3 (oracle bvary) */
         }
      } else if (islod) {
         /* LODQ: no control bits from the generic formula, ctl is set below */
      } else if (tex->op == nir_texop_tex) {
         if (!c->frag && !cmp) { unsup(c, "implicit-lod Sample outside a pixel program (no derivatives)"); return; }
      } else if (!g4) {
         unsup(c, "texture op %d of a texture form beyond plain 2-D", (int)tex->op);
         return;
      }
      if (s.minlod) {
         if (w3 != W_NONE || grad) { unsup(c, "min-LOD together with a register lod / gradients"); return; }
         w3 = W_MINLOD;
      }
      if (cmp) {
         if (w3 != W_NONE || grad || regbias) { unsup(c, "comparison sample with a register lod / gradients / bias / min-LOD"); return; }
         w3 = W_CMP;
      }
      if (arr && tex->op == nir_texop_tex && !cmp && !s.minlod) {
         if (!nir_scalar_is_const(lsc)) { unsup(c, "implicit-lod array sample with a register layer (no oracle row: the constant layer is the immediate of op15677)"); return; }
         const_layer = true;
      }
      ctl = (cmp && !g4 ? 0x2000ull | 0x400 : 0x1e000ull) | 0x800 | (uint64_t)dim << 2 | (uint64_t)lodmode << 8 | ((grad || regbias) ? 0x80 : 0) | (g4 ? 0x20ull | (uint64_t)tex->component << 19 : 0) |
            (g4 && cmp ? 0x400 : 0) | (s.has_offs ? 1 : 0) | (arr ? 0x40000000ull : 0) | (s.minlod ? 1ull << 33 : 0) | (!(cmp || g4) ? 0x200000ull : 0);
      if (constbias) ctl |= 0x80;
      if (islod) ctl = 0x1000000002800ull | (uint64_t)dim << 2;      /* LODQ (oracle lodc / lod3 / lodcube: 0x2804 / 0x280c / 0x2810 with bit 48; the array layer is not read) */
   }
   const bool cubearr_reg = cube && arr && !const_layer && w3 == W_LOD;      /* SAMPLING3 CUBEARR: cube-array SampleLevel, cube index from a register (oracle cubearr_var2: op14746 + op15677 ctl 0x8021ea10) */
   if (cubearr_reg) ctl = (ctl & ~0x40000000ull) | 0x80000000ull;
   const bool ldarr_reg = ld && arr && w3 == W_LDLOD;      /* SAMPLING2: array Load with the layer + level packed into U3 */
   unsigned op = ld ? ((arr && !ldarr_reg) ? 16461 : 16445) : (cmp && !g4) ? (arr ? 15597 : 15581) : islod ? 15581 : ((regbias && w3 != W_BIAS) || (arr && !const_layer && !cubearr_reg)) ? 15693 : 15677;
   /* ZARRPACK (g10_darr_32_m2, M5 capture: `op14741 U3/4 #0x4 <- R1L` (the u16 layer), `op15581 ... #0x80002d04 ... U0/16`; oracle fs_reg / fs_reg_imp for the implicit form 0x80002c04): the layer of an array comparison sample goes in the window word 3 like Apple's register layer,
    * the op is the 2-D one with control bit 31; the half operand U<scratch>/2 of op15597 is only honoured when the layer was written by the preamble (SAMPLING2-DECODE 4.2: a register value never travels through a scratch uniform word; hardware: ZVAL4 ht1129T134112) */
   const bool zpack = (agx3_opts.gg_mask & AGX3_GG_ZCMPREF) && !ld && arr && cmp && !g4 && w3 == W_CMP && !const_layer;
   if (zpack) { op = 15581; ctl = (ctl & ~0x40000000ull) | 0x80000000ull; }
   if (regbias && arr) { unsup(c, "SampleBias of an array texture (the bias and the layer both want the half operand)"); return; }
   bool known = false;
   for (unsigned k = 0; k < sizeof gg_forms / sizeof gg_forms[0]; k++)
      if (gg_forms[k].op == op && gg_forms[k].ctl == ctl) known = true;
   if (op == 15677 && (ctl == 0x21e98c || ctl == 0x21e990 || ctl == 0x21e88c) && !biasx)
      known = false;      /* TEXFORMS2 BIASX rows: without the bit the form stays refused as before */
   if (!known) {
      unsup(c, "texture form op%u control %#llx has no oracle row (GG2SPEC B.1)", op, (unsigned long long)ctl);
      return;
   }
   /* ---- staging ---- */
   struct val cv[3];
   for (unsigned k = 0; k < nco; k++) {
      cv[k] = *valp(c, s.coord, k);
      if (cv[k].k == VK_NONE || cv[k].b) { unsup(c, "texture coordinate without a register value"); return; }
   }
   const unsigned nst = nco + (one2d ? 1u : 0u);
   if (one2d) cv[nco] = (struct val){.k = VK_CONST, .v = 0};
   if (c->ps_gentex && c->blend_const && (w3 != W_NONE || nco == 3 || grad)) {
      unsup(c, "a texture form with a /16 or /32 window in a pixel program that reads the blend constant (the window overlaps U3)");
      return;
   }
   const bool gg_gw8 = grad && c->ps_reads_cbv && dim == 1 && gradwin_ok(c);      /* GRADWIN: a 2-D gradient window at U8/32 */
   if (grad && ((c->ps_reads_cbv && !gg_gw8) || (dim != 1 && dim != 3))) {
      unsup(c, "SampleGrad of a 1-D texture (no oracle window layout) or in a pixel program that reads a constant buffer (the /32 window overlaps the CBV pointers)");
      return;
   }
   unsigned halfw = 0, wbytes = grad ? (dim == 3 ? 64 : 32) : (w3 != W_NONE || nst == 3) ? 16 : nst == 2 ? 8 : 4;
   if (op == 15693 || op == 15597 || op == 16461) halfw = gg_scratch(c);
   unsigned w;
   if (grad) {
      w = gg_gw8 ? 8 : 0;
   } else if (wbytes == 16) {
      if (c->ucoord_next & 1) c->ucoord_next++;
      w = next_coord_window(c);
      c->ucoord_next++;
   } else
      w = next_coord_window(c);
   static const unsigned widx[3] = {0, 1, 2};
   if (cube) {
      /* GG2B3: Apple's in-shader cube face selection (probes/tex k_cube, fs_impl); the oracle listings in this order:
       *   op493 (R<n>L_R<n>H_R<n+1>L) <- (x, y, z)   |major axis| (pair) and the face (third half);  op3680 rcp(|major|);  [op1038 lod -> half]
       *   op520 / op547 <- (x, y, z)  the two other components;  op1574 U<w>, U<w+1> <- 0.5 + 0.5 * c * rcp;  op14741 #0xa U<w+3> <- face   (op14745 #0x2040a face | lod half for a register lod)
       * A uniform argument is a direct source operand (Apple's U14/4 of k_cube); every sample takes its own sequence (Apple recomputes the reciprocal per sample). */
      struct agx3_op so[3];
      for (unsigned k = 0; k < 3; k++) {
         if (cv[k].k == VK_ARG) so[k] = arg_uniform(cv[k].v);
         else { unsigned r; gather(c, &cv[k], 1, &r); so[k] = OP_S(r); }
      }
      if (c->failed) return;
      const bool lvl = w3 == W_LOD || w3 == W_BIAS;      /* BIASX: the bias half rides where the lod half does (oracle bcube_v: op14745 #0x2040a face | bias) */
      if (cmp && w3 != W_CMP) { unsup(c, "cube comparison sample with a register lod"); return; }
      unsigned lr = 0;
      struct agx3_op lsrc = {0};
      if (lvl) {
         struct val lv = *valp(c, w3 == W_BIAS ? s.bias : s.lod, 0);
         if (lv.k == VK_NONE || lv.b) { unsup(c, "cube lod without a register value"); return; }
         if (lv.k == VK_ARG) lsrc = arg_uniform(lv.v);
         else { gather(c, &lv, 1, &lr); lsrc = OP_S(lr); }
      }
      unsigned q = new_tuple(c, 2), rc = agx3_new_vreg(c->f), rs = agx3_new_vreg(c->f), rt = agx3_new_vreg(c->f), lh = lvl ? agx3_new_vreg(c->f) : 0;
      EMIT(c, 493, OP_DT(q, 2), OP_I(0), so[0], OP_I(0), so[1], OP_I(0), so[2], OP_I(0));
      EMIT(c, 3680, OP_D(rc), OP_I(0x20), OP_SO(q, 0), OP_I(0));      /* Apple: #0x20 in the flags word of every cube reciprocal */
      if (lvl) EMIT(c, 1038, OP_DH(lh), OP_I(0), lsrc, OP_I(0), OP_I(0x80));
      EMIT(c, 520, OP_D(rs), OP_I(0), so[0], OP_I(0), so[1], OP_I(0), so[2], OP_I(0));
      EMIT(c, 547, OP_D(rt), OP_I(0), so[0], OP_I(0), so[1], OP_I(0), so[2], OP_I(0));
      EMIT(c, 1574, OP_U(w, 4), OP_I(0), OP_I(0), OP_S(rs), OP_I(0), OP_S(rc), OP_I(4), OP_I(0x20));
      EMIT(c, 1574, OP_U(w + 1, 4), OP_I(0), OP_I(0), OP_S(rt), OP_I(0), OP_S(rc), OP_I(4), OP_I(0x20));
      struct agx3_op face = {.kind = OPK_SRC, .v = q, .off = 1, .half = 1};
      if (lvl && cubearr_reg) {      /* SAMPLING3 CUBEARR (oracle cubearr_var2: `op14746 U3/4, #0x204ca, R1L (face), R1H (lod half), R0 (cube index, f32)`): the cube index travels in the pack, not as a staged half operand */
         struct val iv = *valp(c, nir_scalar_resolved(s.coord, nco).def, nir_scalar_resolved(s.coord, nco).comp);
         unsigned ir;
         if (iv.k == VK_NONE || iv.b) { unsup(c, "cube array index without a register value"); return; }
         gather(c, &iv, 1, &ir);
         unsigned ri = agx3_new_vreg(c->f), ih = agx3_new_vreg(c->f), ip = agx3_new_vreg(c->f);
         EMIT(c, 3792, OP_D(ri), OP_I(0), OP_S(ir), OP_I(0));      /* rint (D3D rounds the slice to nearest) */
         EMIT(c, 10229, OP_DL(ih), OP_I(0), OP_I(2), OP_I(1), OP_S(ri), OP_I(0));      /* f32 -> u16 (Apple's layer conversion) */
         EMIT(c, 14723, OP_D(ip), OP_I(0), OP_I(4), OP_SL(ih), OP_I(0), OP_I(0), OP_I(0));      /* the slice packed into a register (oracle cubearr_var2: op14723 R0, #0x4, R0L; gpudb pack_smpir): a pack, NOT a float (run ht1129T133903: the float index left cube 1 reading cube 0 level 0) */
         EMIT(c, 14746, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(0x204ca), face, OP_I(0), (struct agx3_op){.kind = OPK_SRC, .v = lh, .half = 2}, OP_I(0), OP_S(ip), OP_I(0));
      } else
      if (lvl) EMIT(c, 14745, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(0x2040a), face, OP_I(0), (struct agx3_op){.kind = OPK_SRC, .v = lh, .half = 2}, OP_I(0), OP_I(0));
      else EMIT(c, 14741, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(0xa), face, OP_I(0), OP_I(0), OP_I(0));
      if (cmp) {             /* TEXOPS cube compare (oracle ./scratch/texops/orc/tx cube_cmp*): the reference is the third word of the window, `copy U<w+2>/4 <- ref` */
         struct val rv = *valp(c, s.cmp, 0);
         unsigned rr;
         if (rv.k == VK_NONE || rv.b) { unsup(c, "cube comparison reference without a register value"); return; }
         gather(c, &rv, 1, &rr);
         EMIT(c, 612, OP_U(w + 2, 4), OP_I(0), OP_I(0), OP_S(rr), OP_I(0));
      }
      if (c->failed) return;
   } else
   if (grad) {
      /* the gradients go interleaved per axis: dx.x dy.x dx.y dy.y [dx.z dy.z] at U4.. (2-D: k_2d; 3-D: k_3d oracle, window of 64 bytes, coordinates U0..U2, gradient z at U8 / U9) */
      const unsigned ng = dim == 3 ? 6 : 4;
      struct val g[6] = {*valp(c, s.dx, 0), *valp(c, s.dy, 0), *valp(c, s.dx, 1), *valp(c, s.dy, 1)};
      if (dim == 3) { g[4] = *valp(c, s.dx, 2); g[5] = *valp(c, s.dy, 2); }
      static const unsigned wg[6] = {4, 5, 6, 7, 8, 9};
      for (unsigned k = 0; k < ng; k++)
         if (g[k].k == VK_NONE || g[k].b) { unsup(c, "texture gradient without a register value"); return; }
      stage_u(c, cv, dim == 3 ? 3 : 2, widx, gg_gw8 ? 8 : 0);
      stage_u(c, g, ng, wg, gg_gw8 ? 8 : 0);
      c->ucoord_next = 0;
   } else
      stage_u(c, cv, nst, widx, w);
   if (c->failed)
      return;
   if (w3 != W_NONE && !cube) {
      unsigned mode = 0, r, h;
      nir_def *src = w3 == W_LOD ? s.lod : w3 == W_BIAS ? s.bias : w3 == W_MINLOD ? s.minlod : w3 == W_CMP ? s.cmp : w3 == W_SAMPLE ? s.msidx : s.lod;
      struct val v = src ? *valp(c, src, 0) : (struct val){.k = VK_CONST, .v = 0};
      if (w3 == W_LDLOD && !src) v = (struct val){.k = VK_CONST, .v = 0};
      if (v.k == VK_NONE || v.b) { unsup(c, "texture lod / reference / sample index without a register value"); return; }
      gather(c, &v, 1, &r);
      if (w3 == W_LOD || w3 == W_BIAS) {
         h = agx3_new_vreg(c->f);
         EMIT(c, 1038, OP_DL(h), OP_I(0), OP_S(r), OP_I(0), OP_I(0x80));
         EMIT(c, 14741, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(0x102), OP_SL(h), OP_I(0), OP_I(0), OP_I(0));
      } else if (w3 == W_CMP && (agx3_opts.gg_mask & AGX3_GG_ZCMPREF)) {
         /* ZCMPREF (oracle ./scratch/h-artifacts/m2/zval2/oracle/o_cmp.dis o_cmplz.dis o_gc.dis; captures g8_dgather_cmp program 3 @0084, g8_dcube_cmp program 1 @0144): the f32 reference is the third word of the window,
          * `copy U<w+2>/4 <- ref`; Apple does not pack it into word 3 (no op14741 #0xa) */
         EMIT(c, 612, OP_U(w + 2, 4), OP_I(0), OP_I(0), OP_S(r), OP_I(0));
      } else if (w3 == W_CMP) {
         EMIT(c, 14741, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(0xa), OP_SL(r), OP_I(0), OP_I(0), OP_I(0));
      } else {
         /* min-LOD (#0x101, f16), the integer lod of a Load (#0x103) and the sample index (#0x202c9) are packed from a uniform half in every oracle row (U7/2, U12/2, U8/2): stage the value first */
         if (ldarr_reg) {      /* SAMPLING2 (was probe PH) (oracle ldarr_var2: `op14745 U3/4, #0x20604, R0H (layer), R0L (level)`) */
         struct val lv = *valp(c, nir_scalar_resolved(s.coord, nco).def, nir_scalar_resolved(s.coord, nco).comp);
         unsigned lr;
         if (lv.k == VK_NONE || lv.b) { unsup(c, "array layer without a register value"); return; }
         gather(c, &lv, 1, &lr);
         unsigned P = agx3_new_vreg(c->f);      /* PH2: Apple builds ONE register with the layer in its HIGH half and the level in its LOW half (oracle ldarr_var2: op454 R0H <- layer, R0L = level) */
         EMIT(c, 610, OP_DL(P), OP_I(0), OP_SL(r), OP_I(0));
         EMIT(c, 610, OP_DH(P), OP_I(0), OP_SL(lr), OP_I(0));
         EMIT(c, 14745, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(0x20604), OP_SH(P), OP_I(0), OP_SL(P), OP_I(0), OP_I(0));
         goto lvl_done;
      }
      if (w3 == W_LDLOD) {      /* SAMPLING2 (was probe PE) (oracle ld_varlvl: `op14741 U3/4, #0x103, R0L, #0x10` = the pack straight from the low half of the register that holds the integer level) */
            EMIT(c, 14741, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(0x103), OP_SL(r), OP_I(0), OP_I(0), OP_I(0));
            goto lvl_done;
         }
         unsigned uw = gg_scratch(c);
         if (w3 == W_MINLOD) {
            h = agx3_new_vreg(c->f);
            EMIT(c, 1038, OP_DL(h), OP_I(0), OP_S(r), OP_I(0), OP_I(0x80));
            r = h;
         }
         EMIT(c, 612, OP_U(uw, 4), OP_I(0), OP_I(0), OP_S(r), OP_I(0));
         mode = w3 == W_MINLOD ? 0x101 : w3 == W_LDLOD ? 0x103 : 0x202c9;
         EMIT(c, 14741, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(mode), OP_U(uw, 2), OP_I(0), OP_I(0), OP_I(0));
      }
      lvl_done:;
   }
   uint64_t extra = 0, offs = 0;
   if (s.has_offs)
      offs = (uint64_t)((unsigned)s.offs[0] & 0xf) | (uint64_t)((unsigned)s.offs[1] & 0xf) << 4 | (uint64_t)((unsigned)s.offs[2] & 0xf) << 8;
   if (const_layer) {
      float lf = nir_scalar_as_float(lsc);
      extra = (uint64_t)(int)lrintf(lf < 0 ? 0 : lf);
   }
   if (constbias)
      extra = bias_code;      /* BIASX: the constant bias, round(bias * 64) & 0xfff (oracle b3d_k #0xa0 for 2.5) */
   if (arr && !const_layer && !ldarr_reg && !cubearr_reg) {              /* the layer: a u16 in a half uniform operand (SAMPDEC4 probe PH: the array Load packs it into U3, above) */
      struct val lv = *valp(c, nir_scalar_resolved(s.coord, nco).def, nir_scalar_resolved(s.coord, nco).comp);
      unsigned lr;
      if (lv.k == VK_NONE || lv.b) { unsup(c, "array layer without a register value"); return; }
      gather(c, &lv, 1, &lr);
      if (!ld) {                                   /* sample: rint, then f32 -> u16 (Apple's layer conversion, op3792 + op10229) */
         unsigned rr = agx3_new_vreg(c->f), lh = agx3_new_vreg(c->f);
         EMIT(c, 3792, OP_D(rr), OP_I(0), OP_S(lr), OP_I(0));
         EMIT(c, 10229, OP_DL(lh), OP_I(0), OP_I(2), OP_I(1), OP_S(rr), OP_I(0));
         lr = lh;
      }
      if (zpack)
         EMIT(c, 14741, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(4), OP_SL(lr), OP_I(0), OP_I(0), OP_I(0));
      else
         EMIT(c, 612, OP_U(halfw, 4), OP_I(0), OP_I(0), OP_S(lr), OP_I(0));
   }
   if (regbias && w3 != W_BIAS) {
      struct val bv = *valp(c, s.bias, 0);
      unsigned br, h = agx3_new_vreg(c->f);
      if (bv.k == VK_NONE || bv.b) { unsup(c, "texture bias without a register value"); return; }
      gather(c, &bv, 1, &br);
      EMIT(c, 1038, OP_DL(h), OP_I(0), OP_S(br), OP_I(0), OP_I(0x80));
      EMIT(c, 14741, OP_U(halfw, 4), OP_I(0), OP_I(0), OP_I(0x102), OP_SL(h), OP_I(0), OP_I(0), OP_I(0));
   }
   if (islod) {
      /* LODQ (oracle lodc / lodu / lod3 / lodcube): ONE op15581 with a scalar f32 result per query; nir_texop_lod is vec2 (x clamped, y unclamped): emit the form of each component that is read */
      const unsigned used = nir_def_components_read(&tex->def);
      unsigned rr[2] = {0, 0};
      for (unsigned k = 0; k < 2; k++) {
         if (!(used >> k & 1))
            continue;
         const uint64_t lctl = k ? (ctl & ~0x2000ull) | 0x4000ull : ctl;
         if (k) {
            bool kn = false;
            for (unsigned f = 0; f < sizeof gg_forms / sizeof gg_forms[0]; f++)
               if (gg_forms[f].op == 15581 && gg_forms[f].ctl == lctl) kn = true;
            if (!kn) { unsup(c, "CalculateLevelOfDetailUnclamped of this texture shape (no oracle row for control %#llx)", (unsigned long long)lctl); return; }
         }
         rr[k] = agx3_new_vreg(c->f);
         EMIT(c, 15581, OP_D(rr[k]), OP_I(0), OP_I(lctl), OP_I(0), OP_I(0), OP_U(c->u_tex, 8), OP_I(0), OP_I(s.tidx), OP_U(c->u_smp, 8), OP_I(0), OP_I(s.sidx), OP_U(w, wbytes), OP_I(0x10));
      }
      for (unsigned k = 0; k < tex->def.num_components && k < 2; k++)
         *valp(c, &tex->def, k) = (struct val){.k = VK_REG, .v = rr[k] ? rr[k] : rr[1 - k]};
      return;
   }
   const bool quad = op != 15581 && op != 15597;
   unsigned q = quad ? new_tuple(c, 4) : agx3_new_vreg(c->f);
   struct agx3_op dst = quad ? OP_DT(q, 4) : OP_D(q);
   const unsigned smp = ld ? c->load_smp : s.sidx;
   if (halfw)
      EMIT(c, op, dst, OP_I(0), OP_I(ctl), OP_U(halfw, 2), OP_I(extra), OP_I(offs), OP_U(c->u_tex, 8), OP_I(0), OP_I(s.tidx), OP_U(c->u_smp, 8), OP_I(0), OP_I(smp), OP_U(w, wbytes), OP_I(0x10));
   else
      EMIT(c, op, dst, OP_I(0), OP_I(ctl), OP_I(extra), OP_I(offs), OP_U(c->u_tex, 8), OP_I(0), OP_I(s.tidx), OP_U(c->u_smp, 8), OP_I(0), OP_I(smp), OP_U(w, wbytes), OP_I(0x10));
   if (quad)
      for (unsigned k = 0; k < tex->def.num_components && k < 4; k++)
         *valp(c, &tex->def, k) = (struct val){.k = VK_REG, .v = q, .tup = 1, .comp = k};
   else
      *valp(c, &tex->def, 0) = (struct val){.k = VK_REG, .v = q};
}


static void isel_tex_cs(struct ctx *c, nir_tex_instr *tex)
{
   if (!gg_old_handles(c, tex)) {
      isel_tex_gg(c, tex);
      return;
   }
   /* 2-D array textures (section 13): Sample (pixel, implicit lod) and SampleLevel only; Load / Gather of an array need the hidden size uniforms Apple clamps the layer with (not in our ESL contract) */
   const bool arr = tex->sampler_dim == GLSL_SAMPLER_DIM_2D && tex->is_array && !tex->is_shadow && tex->coord_components == 3 && (tex->op == nir_texop_txl || (c->frag && tex->op == nir_texop_tex));
   if (!arr && agx3_opts.array_clamp && !c->frag && tex->sampler_dim == GLSL_SAMPLER_DIM_2D && tex->is_array && !tex->is_shadow && tex->op == nir_texop_txf && tex->coord_components == 3) {
      emit_tex_load_array(c, tex);
      return;
   }
   if (!arr && tex->sampler_dim == GLSL_SAMPLER_DIM_2D && tex->is_array && !tex->is_shadow && (tex->op == nir_texop_txf || tex->op == nir_texop_tg4)) {
      unsup(c, "%s of a 2-D array texture (Apple clamps the layer against hidden size uniforms of the texture, op12300 / op12489 / op12501 with U8..U11: not in our binding contract)", tex->op == nir_texop_txf ? "Load" : "Gather");
      return;
   }
   if (!arr && (tex->sampler_dim != GLSL_SAMPLER_DIM_2D || tex->is_array || tex->is_shadow || tex->coord_components != 2)) {
      unsup(c, "compute texture instruction on a %s%s%s texture (only 2-D, no array / shadow: the 2-D forms are fitted, the others have oracle rows but no model here)",
            tex->sampler_dim == GLSL_SAMPLER_DIM_2D ? "2-D" : tex->sampler_dim == GLSL_SAMPLER_DIM_3D ? "3-D" : tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE ? "cube" :
            tex->sampler_dim == GLSL_SAMPLER_DIM_1D ? "1-D" : tex->sampler_dim == GLSL_SAMPLER_DIM_BUF ? "buffer" : tex->sampler_dim == GLSL_SAMPLER_DIM_MS ? "multisampled" : "other",
            tex->is_array ? " array" : "", tex->is_shadow ? " shadow" : "");
      return;
   }
   if (tex->dest_type != nir_type_float32 && !(tex->op == nir_texop_txf && (tex->dest_type == nir_type_uint32 || tex->dest_type == nir_type_int32))) {
      unsup(c, "compute texture read with a %s result (Load of float / uint / int textures has one form, oracle k1 / k14 / k15 / k19; sampling is float only)",
            tex->dest_type == nir_type_float16 ? "half" : "non-32-bit");
      return;
   }
   if (c->frag && !c->ps_pixwait) {
      /* Apple's pixel programs: one `pixwait #0x1, #0x200` before the first texture instruction (oracle corpus O: 102 programs; the fs_tex template has it too) */
      if (c->depth || c->loop_level) {
         unsup(c, "the first texture instruction of a pixel shader inside control flow (Apple's pixwait #0x1 #0x200 sits in front of it at the top level)");
         return;
      }
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
      c->ps_pixwait = true;
   }
   bool implicit = c->frag && tex->op == nir_texop_tex;     /* pixel Sample: implicit lod = op15677 #0x21e804 (the fs_tex template's sample, 45 oracle rows) */
   if (c->frag && (tex->op == nir_texop_txb || tex->op == nir_texop_txd) && !arr) {
      isel_tex_bias_grad(c, tex);
      return;
   }
   if (tex->op != nir_texop_txf && tex->op != nir_texop_txl && tex->op != nir_texop_tg4 && !implicit) {
      unsup(c, "compute texture op %d (Load, SampleLevel and Gather are modelled; gradients / size queries / sample-count are not)", (int)tex->op);
      return;
   }
   if (tex->op == nir_texop_tg4 && (tex->dest_type != nir_type_float32 || tex->component > 3)) {
      unsup(c, "Gather of a non-float texture / component %u", tex->component);
      return;
   }
   nir_def *coord = NULL, *lodreg = NULL;
   unsigned tidx = 0, sidx = 0, lodcode = 0;
   bool have_t = false, have_s = false;
   for (unsigned k = 0; k < tex->num_srcs; k++) {
      nir_tex_src *ts = &tex->src[k];
      switch (ts->src_type) {
      case nir_tex_src_coord: coord = ts->src.ssa; break;
      case nir_tex_src_texture_deref: if (!res_index(c, &ts->src, 1, 8, &tidx)) return; have_t = true; break;
      case nir_tex_src_sampler_deref: if (!res_index(c, &ts->src, 2, 16, &sidx)) return; have_s = true; break;
      case nir_tex_src_lod: {
         if (!nir_src_is_const(ts->src)) {
            if (tex->op != nir_texop_txl) {
               unsup(c, "Texture.Load with a mip level in a register (the level is a 14-byte form that is not fitted)");
               return;
            }
            lodreg = ts->src.ssa;
            break;
         }
         if (tex->op == nir_texop_txf) {
            if (nir_src_as_uint(ts->src) != 0) {
               unsup(c, "Texture.Load with mip level %u (the level is a 14-byte form that is not fitted)", (unsigned)nir_src_as_uint(ts->src));
               return;
            }
         } else {
            float l = nir_src_as_float(ts->src);
            if (!(l >= 0.0f && l <= 7.0f) || l != (float)(int)l) {
               unsup(c, "SampleLevel lod %g (integer constant lods 0..7 only: code = lod * 64, oracle k11 / gpudb 0x40..0x140)", (double)l);
               return;
            }
            lodcode = (unsigned)l * 64u;
         }
         break;
      }
      default:
         unsup(c, "compute texture source %d (offsets, gradients, comparators, min-lod are not modelled)", (int)ts->src_type);
         return;
      }
   }
   if (!coord || !have_t || (tex->op != nir_texop_txf && !have_s)) {
      unsup(c, "texture instruction without coordinate / texture / sampler");
      return;
   }
   if (tex->op == nir_texop_txf) {
      emit_tex_load(c, &tex->def, coord, tidx);
      return;
   }
   static const unsigned w01[2] = {0, 1};
   struct val cv[2] = {*valp(c, coord, 0), *valp(c, coord, 1)};
   for (unsigned k = 0; k < 2; k++)
      if (cv[k].k == VK_NONE || cv[k].b) {
         unsup(c, "texture coordinate without a register value");
         return;
      }
   if (arr) {
      /* 2-D array (oracle corpus O ParticleTileRender* / ParticlePS, s12_oracle t1 / t2): layer = op10229 (f32 -> 16 bit, #0x2, #0x1) of rint(z) (op3792); a /16 window [x, y, -, word 3]:
       * constant lod (code = lod * 64, s12_oracle t2 #0x80) / implicit lod: word 3 = op14741 #0x4 (layer), sample #0x8021e904 / #0x8021e804; register lod: word 3 = op14745 #0x20404
       * (layer, f16 lod: op1038), sample #0x8021ea04.  Apple does not clamp the layer of a sample (the hardware does; [needs evidence] out-of-range layers on the M5). */
      struct val zv = *valp(c, coord, 2);
      if (zv.k == VK_NONE || zv.b) {
         unsup(c, "array layer without a register value");
         return;
      }
      unsigned zr, rr = agx3_new_vreg(c->f), lh = agx3_new_vreg(c->f);
      gather(c, &zv, 1, &zr);
      EMIT(c, 3792, OP_D(rr), OP_I(0), OP_S(zr), OP_I(0));
      EMIT(c, 10229, OP_DL(lh), OP_I(0), OP_I(2), OP_I(1), OP_S(rr), OP_I(0));
      unsigned h = 0;
      if (lodreg) {
         unsigned lr;
         struct val lv = *valp(c, lodreg, 0);
         if (lv.k == VK_NONE || lv.b) {
            unsup(c, "texture lod without a register value");
            return;
         }
         gather(c, &lv, 1, &lr);
         h = agx3_new_vreg(c->f);
         EMIT(c, 1038, OP_DL(h), OP_I(0), OP_S(lr), OP_I(0), OP_I(0x80));
      }
      if (c->ps_gentex && c->blend_const) {
         unsup(c, "a 2-D array sample in a pixel program that reads the blend constant (the /16 coordinate window U0..U3 overlaps U3)");
         return;
      }
      if (c->ucoord_next & 1)
         c->ucoord_next++;
      unsigned w = next_coord_window(c);
      c->ucoord_next++;
      stage_u(c, cv, 2, w01, w);
      if (c->failed)
         return;
      if (h)
         EMIT(c, 14745, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(0x20404), OP_SL(lh), OP_I(0), OP_SL(h), OP_I(0), OP_I(0));
      else
         EMIT(c, 14741, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(0x4), OP_SL(lh), OP_I(0), OP_I(0), OP_I(0));
      unsigned q = new_tuple(c, 4);
      EMIT(c, 15677, OP_DT(q, 4), OP_I(0), OP_I(h ? 0x8021ea04u : implicit ? 0x8021e804u : 0x8021e904u), OP_I(h || implicit ? 0 : lodcode), OP_I(0), OP_U(c->u_tex, 8), OP_I(0), OP_I(tidx), OP_U(c->u_smp, 8), OP_I(0), OP_I(sidx), OP_U(w, 16), OP_I(0x10));
      for (unsigned k = 0; k < 4; k++)
         *valp(c, &tex->def, k) = (struct val){.k = VK_REG, .v = q, .tup = 1, .comp = k};
      return;
   }
   if (lodreg) {
      /* SampleLevel with the lod in a register (oracle k18, s11_oracle l1..l4): f32 -> f16 (op1038), `op14741 U<w+3>/4 <- pack(lod.L, #0x102)` into word 3 of a /16 window, op15677 #0x21ea04 */
      struct val lv = *valp(c, lodreg, 0);
      if (lv.k == VK_NONE || lv.b) {
         unsup(c, "texture lod without a register value");
         return;
      }
      if (c->ps_gentex && c->blend_const) {
         unsup(c, "a register-lod sample in a pixel program that reads the blend constant (the /16 coordinate window U0..U3 overlaps U3)");
         return;
      }
      if (c->ucoord_next & 1)
         c->ucoord_next++;
      unsigned w = next_coord_window(c);
      c->ucoord_next++;                              /* the /16 window takes two coordinate windows */
      unsigned lr, h = agx3_new_vreg(c->f);
      gather(c, &lv, 1, &lr);
      EMIT(c, 1038, OP_DL(h), OP_I(0), OP_S(lr), OP_I(0), OP_I(0x80));
      stage_u(c, cv, 2, w01, w);
      if (c->failed)
         return;
      EMIT(c, 14741, OP_U(w + 3, 4), OP_I(0), OP_I(0), OP_I(0x102), OP_SL(h), OP_I(0), OP_I(0), OP_I(0));
      unsigned q = new_tuple(c, 4);
      EMIT(c, 15677, OP_DT(q, 4), OP_I(0), OP_I(0x21ea04u), OP_I(0), OP_I(0), OP_U(c->u_tex, 8), OP_I(0), OP_I(tidx), OP_U(c->u_smp, 8), OP_I(0), OP_I(sidx), OP_U(w, 16), OP_I(0x10));
      for (unsigned k = 0; k < 4; k++)
         *valp(c, &tex->def, k) = (struct val){.k = VK_REG, .v = q, .tup = 1, .comp = k};
      return;
   }
   unsigned w = next_coord_window(c);
   stage_u(c, cv, 2, w01, w);
   if (c->failed)
      return;
   unsigned q = new_tuple(c, 4);
   /* SampleLevel: #0x21e904 + the lod code (oracle k4 / k11); Gather: #0x1e824 | component << 19 (oracle k17, gpudb 0x9e824 / 0x11e824; component 3 extrapolates the 2-bit field) */
   EMIT(c, 15677, OP_DT(q, 4), OP_I(0), OP_I(tex->op == nir_texop_tg4 ? 0x1e824u | tex->component << 19 : implicit ? 0x21e804u : 0x21e904u), OP_I(lodcode), OP_I(0), OP_U(c->u_tex, 8), OP_I(0), OP_I(tidx), OP_U(c->u_smp, 8), OP_I(0), OP_I(sidx), OP_U(w, 8), OP_I(0x10));
   for (unsigned k = 0; k < 4; k++)
      *valp(c, &tex->def, k) = (struct val){.k = VK_REG, .v = q, .tup = 1, .comp = k};
}

/* CAPIMPL5: element of a pixel RW texture = its rank among the program's RW textures (agx3c_frag.c psimg_scan) */
static bool ps_img_index(struct ctx *c, nir_src *src, unsigned *idx)
{
   nir_deref_instr *d = nir_src_as_deref(*src);
   if (!d || d->deref_type != nir_deref_type_var || d->var->data.descriptor_set != 0) {
      unsup(c, "an array of RW textures in a pixel shader");
      return false;
   }
   for (unsigned k = 0; k < agx3_opts.ps_img_n; k++)
      if (AGX3_PS_UAV_BIND0 + agx3_opts.ps_img_reg[k] == d->var->data.binding) {
         *idx = k;
         return true;
      }
   unsup(c, "RW texture binding %u is not one of the pixel shader's u0..u7", d->var->data.binding);
   return false;
}

/* S6-W2 (AGX3_GG_PSATOM, G7DECB P3; oracle a_fragment_noresult_add / b_early_target_add, tests/data/psuav/oracle):  an image atomic without a result in a pixel shader.  Apple's core:
 *   copy U0/4 <- x; copy U1/4 <- y; pixwait #0 #1 #0x200
 *   op16257 R.R = texel address of the image state of the handle word (U<table>/8, handle U<h>/4, samplers U<smp>/8, window U0/8)
 *   op10918 #ctl, R.R, value: the device atomic, add 0x20040200 (umin 4, umax 6, and 8, or 9, xor a)
 * Apple wraps it in a SIMD reduction (E12, one atomic per SIMD group carrying the lane count) and a coverage guard; this first form is one atomic per lane (the hardware measures whether colliding lanes add exactly).
 * The handle word of RW texture k is U(2 * pairs + k)/4 (oracle v1: U6/4, U7/4 of the late form); the UMD fills it. */
static void isel_ps_img_atomic(struct ctx *c, nir_intrinsic_instr *in, unsigned idx, nir_def *coord)
{
   unsigned code;
   if (in->intrinsic != nir_intrinsic_image_deref_atomic || in->def.bit_size != 32 || !atomic_code(nir_intrinsic_atomic_op(in), &code)) {
      unsup(c, "pixel RW texture atomic (NIR op %d): the oracle forms are the 32-bit add / min / max / and / or / xor without a result", (int)nir_intrinsic_atomic_op(in));
      return;
   }
   /* OITCHAIN part B (OITB-DECODE B1; oracle fs_oit.dis program 1 / fs_result): behind the bit the atomic may have a used result (op10966, the shape isel_cs_img_atomic emits) and may sit beside CBV / UAV buffer
    * pairs, the handle words then move behind the last pair (AGX3_PSF_PAIRS: the pair index of the highest CBV / UAV cell, from the pixel front end) */
   const bool oit = (agx3_opts.gg_mask & AGX3_GG_OITCHAIN) != 0;
   const bool res = !list_is_empty(&in->def.uses);
   if (res && !oit) {
      unsup(c, "pixel RW texture atomic with a result (op10966: not modelled)");
      return;
   }
   if ((agx3_opts.ps_img_cbv || agx3_opts.ps_uav_n) && !oit) {
      unsup(c, "pixel RW texture atomics together with a constant buffer or a UAV buffer (Apple puts the handle words behind the buffer pairs: oracle v3 U8/4; not modelled)");
      return;
   }
   struct val cv[2] = {*valp(c, coord, 0), *valp(c, coord, 1)};
   struct val dv = *valp(c, in->src[3].ssa, 0);
   if (cv[0].k == VK_NONE || cv[0].b || cv[1].k == VK_NONE || cv[1].b || dv.k == VK_NONE || dv.b) {
      unsup(c, "pixel RW texture atomic with a coordinate or value without a register");
      return;
   }
   static const unsigned w01[2] = {0, 1};
   unsigned data;
   if (dv.k == VK_SR) {
      unsigned r = fresh_rld(c, dv.v);
      data = agx3_new_vreg(c->f);
      EMIT(c, 11079, OP_D(data), OP_I(0), OP_I(0), OP_S(r), OP_I(0));
   } else
      gather(c, &dv, 1, &data);
   if (c->failed)
      return;
   stage_u(c, cv, 2, w01, 0);
   if (c->failed)
      return;
   /* the words behind the pairs: Apple's U6/4, U7/4 .. (oracle v1: two textures); behind CBV / UAV pairs they move up (fs_result U8, fs_oit U14: 2 * (last pair + 1)) */
   const unsigned lastpair = AGX3_PSF_PAIRS(agx3_opts.ps_img_form);
   const unsigned handle = 2 * ((c->u_smp / 2 > lastpair ? c->u_smp / 2 : lastpair) + 1) + idx;
   if (handle >= AGX3_BL_UNI_WORDS) {
      unsup(c, "pixel RW texture atomic: the handle word U%u is past the 32-word pixel window", handle);
      return;
   }
   unsigned q = new_tuple(c, 2);
   EMIT(c, 16257, OP_DT(q, 2), OP_I(0), OP_I(0x180000001e904ull), OP_I(0), OP_I(0), OP_U(c->u_tex, 8), OP_I(0), OP_U(handle, 4), OP_I(0), OP_U(c->u_smp, 8), OP_I(0), OP_I(1), OP_U(0, 8), OP_I(0x10));
   if (res) {
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, 10966, OP_D(d), OP_I(0), OP_I(0x20040200 | code), OP_ST(q, 2), OP_I(0), OP_I(0), OP_I(0), OP_I(1), OP_S(data), OP_I(0));
      *valp(c, &in->def, 0) = (struct val){.k = VK_REG, .v = d};
      return;
   }
   EMIT(c, 10918, OP_I(0), OP_I(0x20040200 | code), OP_ST(q, 2), OP_I(0), OP_I(0), OP_I(0), OP_I(1), OP_S(data), OP_I(0));
}

/* UAVATOM1 (AGX3_GG_CSIMGATOM; oracle UAVCS-DECODE-data/oracle_imgatom k_add / k_addr / k_xchg / k_cmpx / k_min .., capg_rows_csimgatom.tsv, M1 G17X, Metal texture2d atomics in a kernel): an image atomic in a COMPUTE kernel.
 *   op16257 R.R = texel address: table U<u_tex>/8 (the texture-state pair), handle word U<h>/4 (behind the last buffer pair: off = 5 until fix_tgbase), samplers U<u_smp>/8, window U<w>/8 (x, y staged)
 *   op10918 #0x2004020<code>, R.R, value      without a result: add 0, umin 4, imin 5, umax 6, imax 7, and 8, or 9, xor a
 *   op10966 R<d>, .., R.R, value              with a result (code as above, exchange 2: an exchange without a result takes this form with an unused destination)
 *   op10967 R<d>, #0x20040203, R.R, (new, compare)   compare-exchange (CompareStore = the same with the result dropped)
 * Apple wraps the pixel form in the E12 SIMD reduction; this first form is one atomic per lane (colliding lanes: the hardware's own atomic, as the per-lane device atomics). */
static void isel_cs_img_atomic(struct ctx *c, nir_intrinsic_instr *in, unsigned idx, nir_def *coord)
{
   unsigned code;
   const bool swap = in->intrinsic == nir_intrinsic_image_deref_atomic_swap;
   const bool res = !list_is_empty(&in->def.uses);
   const nir_atomic_op aop = nir_intrinsic_atomic_op(in);
   if (in->def.bit_size != 32 || !(swap ? (aop == nir_atomic_op_cmpxchg ? (code = 3, true) : false) : aop == nir_atomic_op_xchg ? (code = 2, true) : atomic_code(aop, &code))) {
      unsup(c, "compute RW texture atomic (NIR op %d) on %u bits: the oracle forms are the 32-bit add / min / max / and / or / xor, exchange and compare-exchange", (int)aop, in->def.bit_size);
      return;
   }
   struct val cv[2] = {*valp(c, coord, 0), *valp(c, coord, 1)};
   if (cv[0].k == VK_NONE || cv[0].b || cv[1].k == VK_NONE || cv[1].b) {
      unsup(c, "compute RW texture atomic with a coordinate without a register");
      return;
   }
   unsigned data = 0, pair = 0, r[2];
   for (unsigned k = 0; k < (swap ? 2u : 1u); k++) {
      struct val dv = *valp(c, in->src[3 + k].ssa, 0);
      if (dv.k == VK_NONE || dv.b) {
         unsup(c, "compute RW texture atomic with a value without a register");
         return;
      }
      if (dv.k == VK_SR) {
         unsigned t = fresh_rld(c, dv.v);
         r[k] = agx3_new_vreg(c->f);
         EMIT(c, 11079, OP_D(r[k]), OP_I(0), OP_I(0), OP_S(t), OP_I(0));
      } else
         gather(c, &dv, 1, &r[k]);
   }
   if (c->failed)
      return;
   if (swap) {
      pair = new_tuple(c, 2);
      struct agx3_op qo[3] = { OP_DT(pair, 2), OP_S(r[1]), OP_S(r[0]) };      /* the hardware pair is (new, compare): the NIR sources are compare, new (as the shared / device swaps) */
      emit_ops(c, AGX3_ID_QBUILD, qo, 3);
   } else
      data = r[0];
   static const unsigned w01[2] = {0, 1};
   const unsigned w = next_coord_window(c);
   stage_u(c, cv, 2, w01, w);
   if (c->failed)
      return;
   const struct agx3_op handle = {.kind = OPK_UNI, .v = idx, .off = 5, .imm = 4};
   if (idx + 1 > c->f->img_nwords)
      c->f->img_nwords = idx + 1;
   unsigned q = new_tuple(c, 2);
   EMIT(c, 16257, OP_DT(q, 2), OP_I(0), OP_I(0x180000001e904ull), OP_I(0), OP_I(0), OP_U(c->u_tex, 8), OP_I(0), handle, OP_I(0), OP_U(c->u_smp, 8), OP_I(0), OP_I(0), OP_U(w, 8), OP_I(0x10));
   if (swap || res || code == 2) {
      unsigned d = agx3_new_vreg(c->f);
      if (swap)
         EMIT(c, 10967, OP_D(d), OP_I(0), OP_I(0x20040200 | code), OP_ST(q, 2), OP_I(0), OP_I(0), OP_I(0), OP_I(1), OP_ST(pair, 2), OP_I(0));
      else
         EMIT(c, 10966, OP_D(d), OP_I(0), OP_I(0x20040200 | code), OP_ST(q, 2), OP_I(0), OP_I(0), OP_I(0), OP_I(1), OP_S(data), OP_I(0));
      if (res)
         *valp(c, &in->def, 0) = (struct val){.k = VK_REG, .v = d};
      else {
         /* the result is dropped (CompareStore, an exchange without a result): the destination is written when the atomic completes, so it stays reserved until the token is waited (hardware probe csimg-diag3:
          * a dead destination register that a later constant took was overwritten by the late result: `old == 2` compared against 3).  A staging copy of it into a free window word (the wait pass gives
          * it the wait on the result's token; unlike a register copy nothing removes it) is the use */
         EMIT(c, 612, OP_U(next_coord_window(c), 4), OP_I(0), OP_I(0), OP_S(d), OP_I(0));
      }
      return;
   }
   EMIT(c, 10918, OP_I(0), OP_I(0x20040200 | code), OP_ST(q, 2), OP_I(0), OP_I(0), OP_I(0), OP_I(1), OP_S(data), OP_I(0));
}

static void isel_image_cs(struct ctx *c, nir_intrinsic_instr *in)
{
   /* GG5SPEC T.4 (AGX3_GG_UAVTEX): 1-D and 3-D image STORES (oracle t5 k_img1d_v / k_img3d_v: the 2-D control with y = 0 staged, and for 3-D the window [x, y, z, -, v0..v3] with control bit 3); loads, atomics and arrays stay refused */
   enum glsl_sampler_dim idim = nir_intrinsic_image_dim(in);
   bool store_gg = in->intrinsic == nir_intrinsic_image_deref_store && !nir_intrinsic_image_array(in) && (idim == GLSL_SAMPLER_DIM_1D || idim == GLSL_SAMPLER_DIM_3D);
   if (!store_gg && (idim != GLSL_SAMPLER_DIM_2D || nir_intrinsic_image_array(in))) {
      unsup(c, "RW texture access that is not 2-D (the 2-D image forms are the oracle k3 / k6 / k7 / k12 / k13 ones)");
      return;
   }
   const bool atom = in->intrinsic != nir_intrinsic_image_deref_load && in->intrinsic != nir_intrinsic_image_deref_store;
   const bool csatom = atom && !c->frag && (agx3_opts.gg_mask & AGX3_GG_CSIMGATOM);      /* UAVATOM1 */
   if (atom && !csatom && !(c->frag && c->ps_img && (agx3_opts.ps_img_form & AGX3_PSF_ATOMIC))) {
      unsup(c, "RW texture atomics (op16257 + the E12 reduction shape of g_k_imgatom are decoded; the pixel form needs the atomic window form, the compute form is not modelled: AGX3C_GG_CSIMGATOM)");
      return;
   }
   if (atom && !csatom && (agx3_opts.ps_img_form & AGX3_PSF_PLAIN)) {
      unsup(c, "RW texture atomics together with plain RW texture loads / stores in one pixel shader (the atomic window has no write-state pair)");
      return;
   }
   unsigned idx;
   if (c->ps_img ? !ps_img_index(c, &in->src[0], &idx) : !res_index(c, &in->src[0], 1, 8, &idx))
      return;
   if (!atom) {
      nir_src *lod = &in->src[in->intrinsic == nir_intrinsic_image_deref_load ? 3 : 4];
      if (!nir_src_is_const(*lod) || nir_src_as_uint(*lod) != 0) {
         unsup(c, "RW texture access at a mip level other than 0");
         return;
      }
   }
   nir_def *coord = in->src[1].ssa;
   if (c->frag && !c->ps_pixwait) {
      /* CAPIMPL5 (oracle fs_pst = g4_psuav_tex C): `pixwait #0x1, #0x200` in front of the first texture / image instruction, as for sampling */
      if (c->depth || c->loop_level) {
         unsup(c, "the first RW texture access of a pixel shader inside control flow (Apple's pixwait #0x1 #0x200 sits in front of it at the top level)");
         return;
      }
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
      c->ps_pixwait = true;
   }
   if (atom) {
      if (csatom)
         isel_cs_img_atomic(c, in, idx, coord);
      else
         isel_ps_img_atomic(c, in, idx, coord);
      return;
   }
   if (in->intrinsic == nir_intrinsic_image_deref_load) {
      nir_alu_type dt = nir_intrinsic_dest_type(in);
      if (dt != nir_type_float32 && dt != nir_type_uint32 && dt != nir_type_int32) {      /* oracle k21: a uint RW read is the float form */
         unsup(c, "RW texture read with a sub-word result");
         return;
      }
      if (c->cs_imgstore && !c->frag) {      /* oracle k7 (read_write texture): two fences in front of the read (a pixel program has none: fs_pst, raster order) */
         EMIT(c, 466, OP_I(0), OP_I(0x468), OP_I(0));
         EMIT(c, 466, OP_I(0), OP_I(0x466), OP_I(0));
      }
      emit_tex_load(c, &in->def, coord, idx);
      return;
   }
   nir_alu_type st = nir_intrinsic_src_type(in);
   uint64_t ctl;
   if (st == nir_type_float32)
      ctl = 0x20405200004ull;            /* oracle k6 / k7: four values given */
   else if (st == nir_type_uint32 || st == nir_type_int32)
      ctl = 0x20405000004ull;            /* oracle k16 (uint4) and k20 (int4): bit 21 clear */
   else {
      unsup(c, "RW texture store of a sub-word value");
      return;
   }
   nir_def *data = in->src[3].ssa;
   struct val v[7];
   const bool d3 = idim == GLSL_SAMPLER_DIM_3D;
   const unsigned ncd = d3 ? 3 : 2, nv = ncd + 4;      /* coordinates (1-D: y is the constant 0), then the four values */
   v[0] = *valp(c, coord, 0);
   v[1] = idim == GLSL_SAMPLER_DIM_1D ? (struct val){.k = VK_CONST, .v = 0} : *valp(c, coord, 1);
   if (d3)
      v[2] = *valp(c, coord, 2);
   for (unsigned k = 0; k < 4; k++) {
      v[ncd + k] = k < data->num_components ? *valp(c, data, k) : (struct val){.k = VK_CONST, .v = k == 3 && st == nir_type_float32 ? 0x3f800000u : k == 3 ? 1u : 0u};
      if (v[ncd + k].k == VK_UNDEF)
         v[ncd + k] = (struct val){.k = VK_CONST, .v = 0};
   }
   for (unsigned k = 0; k < nv; k++)
      if (v[k].k == VK_NONE || v[k].b) {
         unsup(c, "RW texture store of a value without a register (a boolean)");
         return;
      }
   if (d3)
      ctl |= 8;
   /* section 17 (INTEGRATION 026.6 item 2), behind AGX3C_ARRAY_CLAMP with the array words: Apple clamps both store coordinates against ONE hidden word (oracle csimgwrite:
    * `op12489 U0/4 = (x <u U4/4) ? x : U4/4`, the same for y with the same U4), i.e. a coordinate beyond any texture, not the texture's size: the clamp keeps the 16-bit coordinate from
    * wrapping into the texture, the hardware's bounds check drops the store (D3D: out-of-range UAV writes are discarded; a negative int coordinate is a huge unsigned one). Ours: the
    * op12300 umin of the array Load (capg_rows_arrld.tsv) against U<a>/4 of the array qword (0xffff, agx3_binding.h AGX3_CS_ARR_QWORD), then the staging copy. */
   if (agx3_opts.array_clamp) {
      const struct agx3_op ux = {.kind = OPK_UNI, .v = 0, .off = 3, .imm = 4};
      for (unsigned k = 0; k < ncd; k++) {
         if (k == 1 && idim == GLSL_SAMPLER_DIM_1D)
            continue;                      /* y of a 1-D store is the constant 0 */
         unsigned r, rc = agx3_new_vreg(c->f);
         gather(c, &v[k], 1, &r);
         if (c->failed)
            return;
         EMIT(c, 12300, OP_D(rc), OP_I(0), OP_I(0x9), OP_S(r), OP_I(0), ux, OP_I(0), OP_S(r), OP_I(0), ux, OP_I(0));
         v[k] = (struct val){.k = VK_REG, .v = rc};
      }
      c->f->arr_words = true;
   }
   static const unsigned word2[6] = {0, 1, 2, 3, 6, 7};    /* window [x, y, v0, v1, -, -, v2, v3] (g_k_tex, oracle k6) */
   static const unsigned word3[7] = {0, 1, 2, 4, 5, 6, 7};  /* 3-D window [x, y, z, -, v0, v1, v2, v3] (oracle t5 k_img3d_v) */
   const unsigned *word = d3 ? word3 : word2;
   /* IMGSTORE.md 6: Apple's windows.  Every M5 capture stages the k-th store of a kernel at U(8k)/32 (c2_twr_* U0; g_k_tex U0, U8; c_tex_write U0, U8, U16; c2_tmip_write U0 .. U24),
    * and the LDSHDR sizes byte 1 the UMD derives from the highest staged word (agx3c_result.ustage_end >> 3) is the byte Apple writes; our old U24/32 window needs byte 1 = 4 and failed on
    * hardware with Apple's byte 1 = 1 (M2-PREP 77).  A kernel that also reads a texture keeps U0..U7 for the coordinate windows (U0/8, U2/8, U0/16) and stores from U8.  Five or more stores
    * re-use the windows in turn (no capture).  A constant alpha of 0.0 / 1.0 is Apple's defaulted-alpha form (operand 1 bits 44..47 = 1 / 2, U<w>+7 not staged: the oracle csimgwrite
    * program and c2_twr_*); AGX3C_IMGST_OLD gives the csw3 store (U24/32, four values staged). */
   unsigned win = AGX3_CS_UWIN_IMG, nst = 6;
   if (!agx3_opts.imgst_old) {
      win = c->cs_texread && !c->frag ? 8 + 8 * (c->nimgst % 3) : 8 * (c->nimgst % 4);     /* CAPIMPL5: a pixel program stores from U0/32 although it reads (fs_pst: U0/32, U8/32) */
      if (!d3 && st == nir_type_float32 && v[5].k == VK_CONST && (v[5].v == 0 || v[5].v == 0x3f800000u)) {
         ctl |= (uint64_t)(v[5].v ? 2 : 1) << 44;
         nst = 5;
      }
   }
   if (d3)
      nst = 7;
   c->nimgst++;
   stage_u(c, v, nst, word, win);
   if (c->failed)
      return;
   EMIT(c, 11840, OP_I(0), OP_I(ctl), OP_U(c->u_img, 8), OP_I(0), OP_I(idx), OP_U(win, 32), OP_I(0x10), OP_I(0), OP_I(0), OP_I(0));
}

/* INTEGRATION.md 015: data-dependent discard, Apple's alpha-test frame (oracle CutoutDepthPS / DepthViewerPS and our scenes/da_ps through the oracle):
 *   rld16 T.L = SR_INSTVAL                                   (token 1)
 *   op11089 T.H, #flags, #0, T.L, #0x400                     the coverage word (the bytes of g_c_discard / CutoutDepthPS / da_ps)
 *   op11095 M.L, #flags, T.L, #0, T.H, #0x400
 *   op10713 M.H, #flags, #0x1, a, #m, #imm8f, #0, Z.L, #0x10    `a < cutoff` with the cutoff as the 8-bit float immediate; Z.L = 0x0100 (Apple: a constant-block half, agx3_binding.h AGX3_PS_DISCARD_KEEP)
 *   copy U0/4 <- M (token 1); pixwait #0 #1 #0x200 (unless a texture put it in front already); pixwait #0 #0 #1; cmsk #wait, U0/4, #token|0x10; pixrel #0 #1
 * Only the shape with a capture: demote_if / terminate_if at the top level, the condition `x < c` (flt) with c a constant the 8-bit float holds exactly, one discard per program.
 * A cutoff from a constant buffer (Apple: op10693 / op10703 with the value in a uniform that its preamble fills) is refused: our CBV values are device loads into registers. */
/* MSAAFIX3 (AGX3_PK_SMASK): Apple's [[sample_mask]] output frame (r3_ms4_smask, a constant mask 0x5 at 4x, the first instructions of the program; bytes in capg_rows_msaafix3.tsv):
 *   rld16 T.H = SR_CVGINFO; and16 M.L = T.H & 0xff; and16 T.H = T.H & 0xff (op427); iadd M.L = M.L + T.H; ldimm M.H = mask << 8; copy U0/4 <- M; pixwait #0 #1 #0x200; pixwait #0 #0 #1;
 *   cmsk #wait, U0/4, #token|0x10; pixrel #0 #1
 * Apple puts it first; ours goes behind the body like the discard frame (the copy writes U0/4).  The mask is the pipeline's D3D sample mask AND the constant SV_Coverage output (smask_scan); the D3D blend-state mask without an SV_Coverage output takes the same frame (I: Metal has no pipeline mask) */
static void frag_smask_frame_u(struct ctx *c, unsigned mask, unsigned u)
{
   unsigned T = agx3_new_vreg(c->f), M = agx3_new_vreg(c->f);
   EMIT(c, 14981, OP_DH(T), OP_I(0), OP_SR(SR_CVGINFO), OP_I(0));
   EMIT(c, 454, OP_DL(M), OP_I(0x20), OP_SH(T), OP_I(0x10), OP_I(0xff));
   EMIT(c, 427, OP_DH(T), OP_I(0x20), OP_SH(T), OP_I(0), OP_I(0xff));
   EMIT(c, 11095, OP_DL(M), OP_I(0), OP_SL(M), OP_I(0), OP_SH(T), OP_I(0));
   EMIT(c, 12716, OP_DH(M), OP_I(0), OP_I((mask & 0xffu) << 8));
   EMIT(c, 612, OP_U(u, 4), OP_I(0), OP_I(0), OP_S(M), OP_I(0));
   if (!c->ps_pixwait) {
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
      c->ps_pixwait = true;
   }
   EMIT(c, 14764, OP_I(0), OP_I(0), OP_I(1));
   EMIT(c, 14347, OP_I(0), OP_U(u, 4), OP_I(0x10));
   EMIT(c, 14763, OP_I(0), OP_I(1));
}

static void frag_smask_frame(struct ctx *c)
{
   c->smask_frame = true;
   frag_smask_frame_u(c, agx3_opts.smask, 0);
}

static void emit_flag(struct ctx *c, unsigned rc, bool ne);
static void emit_pop(struct ctx *c, unsigned n);

/* MSCOLOR2 (oracle disc_s4 / discv_s4 / disc_dep_s4, Metal discard_fragment at 4x): no per-pixel select of the coverage half as at one sample.  The discard is a flagged scope that kills the pixel's samples,
 *   pixwait #1 #0x200; FLAG0 = (condition != 0); op602 #0, FLAG0, #1; ldimm U0/4 = 0x00ff; cmsk U0/4 (mask half 0 = no sample survives); op597 #1
 * followed by the sample-mask frame with the full mask (rld16 SR_CVGINFO; and; and; add; ldimm 0xf00; copy U1/4; pixwait #0 #1; cmsk U1/4; pixrel #0 #1), then the colour's own coverage read */
static void frag_discard_ms(struct ctx *c, nir_def *cd)
{
   struct val cv = *valp(c, cd, 0);
   unsigned rc;
   if (cv.k != VK_REG) {
      unsup(c, "a discard with a condition that is not a register at %u samples (the oracle form tests a flag)", agx3_opts.ms);
      return;
   }
   gather(c, &cv, 1, &rc);
   if (c->failed)
      return;
   if (!c->ps_pixwait) {
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
      c->ps_pixwait = true;
   }
   emit_flag(c, rc, !cv.neg);
   EMIT(c, 602, OP_I(0), OP_F(0), OP_I(1));
   unsigned K = agx3_new_vreg(c->f);
   EMIT(c, 12715, OP_D(K), OP_I(0), OP_I(0xff));         /* Apple: op12717 ldimm straight into U0/4 (no table entry): the value goes through a register and the copy */
   EMIT(c, 612, OP_U(0, 4), OP_I(0), OP_I(0), OP_S(K), OP_I(0));
   EMIT(c, 14347, OP_I(0), OP_U(0, 4), OP_I(0x10));
   emit_pop(c, 1);
   frag_smask_frame_u(c, 0xf, 1);
   c->f->ps_discard = true;
   c->ms_discard = true;
}

/* MSCOLOR2 (oracle a2c_v_s4, a2c_s4; capture r3_a2c): alpha to coverage at 4x.  value = alpha * 255.0 (a half register: Apple's U6/2 constant), flt2int (op10225 #4), M.H = op584 (the sample mask of that
 * integer), then the coverage frame: rld16 T.L = SR_CVGINFO; M.L = T.L & 0xff; M.H = M.H & 0xf; T.H = T.L & 0xff; M.H = op11089; M.L = op11095 (M.L, T.H); M.H = op11089; copy U0/4 <- M; pixwait; cmsk; pixrel */
static nir_def *g_a2c_kill, *g_a2c_alpha;

static void frag_a2c_ms(struct ctx *c, nir_def *alpha)
{
   struct val av = *valp(c, alpha, 0);
   unsigned ra;
   if (agx3_opts.ms != 4) {
      unsup(c, "alpha to coverage at %u samples (the oracle has 4)", agx3_opts.ms);
      return;
   }
   gather(c, &av, 1, &ra);
   if (c->failed)
      return;
   unsigned K = agx3_new_vreg(c->f), V = agx3_new_vreg(c->f), I = agx3_new_vreg(c->f), T = agx3_new_vreg(c->f), M = agx3_new_vreg(c->f);
   EMIT(c, 12716, OP_DL(K), OP_I(0), OP_I(0x5bf8));                                   /* half 255.0 */
   EMIT(c, 3313, OP_D(V), OP_I(0), OP_S(ra), OP_I(0), OP_SL(K), OP_I(0));
   EMIT(c, 10225, OP_D(I), OP_I(0), OP_I(4), OP_I(0), OP_S(V), OP_I(0));
   EMIT(c, 584, OP_DH(M), OP_I(0), OP_I(2), OP_S(I), OP_I(0));
   EMIT(c, 14981, OP_DL(T), OP_I(0), OP_SR(SR_CVGINFO), OP_I(0));
   EMIT(c, 454, OP_DL(M), OP_I(0x20), OP_SL(T), OP_I(0x20), OP_I(0xff));
   EMIT(c, 454, OP_DH(M), OP_I(0x20), OP_SH(M), OP_I(0), OP_I(0xf));
   EMIT(c, 427, OP_DH(T), OP_I(0x20), OP_SL(T), OP_I(0), OP_I(0xff));
   EMIT(c, 11089, OP_DH(M), OP_I(0), OP_I(0), OP_SH(M), OP_I(0x400));
   EMIT(c, 11095, OP_DL(M), OP_I(0), OP_SL(M), OP_I(0), OP_SH(T), OP_I(0x400));
   EMIT(c, 11089, OP_DH(M), OP_I(0), OP_I(0), OP_SH(M), OP_I(0x400));
   EMIT(c, 612, OP_U(0, 4), OP_I(0), OP_I(0), OP_S(M), OP_I(0));
   if (!c->ps_pixwait) {
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
      c->ps_pixwait = true;
   }
   EMIT(c, 14764, OP_I(0), OP_I(0), OP_I(1));
   EMIT(c, 14347, OP_I(0), OP_U(0, 4), OP_I(0x10));
   EMIT(c, 14763, OP_I(0), OP_I(1));
   c->f->ps_discard = true;
   c->ms_discard = true;
}

/* UAVDISC (opt-in bit UAVDISC; oracle uavdisc.metal, FPSEM-DECODE section 8): a discard in a pixel program with UAV stores and no [earlydepthstencil].  Apple's frame is ONE cmsk with a short coverage word:
 *   op610 R0L <- kill flag (half); op575 R0H = 0; op612 U18/4 <- R0; op14347 #0x2000000, U18/4, #0x200010
 * with no new pixwait / pixrel (the early pixwait covers it) and no INSTVAL chain; the stores behind it need no software test (the hardware drops the stores of a killed lane); the late depth frame follows
 * the body as without a discard (frag_psuav_late / frag_depth_out). */
static void frag_discard_uav(struct ctx *c, nir_def *cd)
{
   struct val cv = *valp(c, cd, 0);
   unsigned kv;
   if (cv.k == VK_CONST) {
      struct val kc = {.k = VK_CONST, .v = cv.v ? 1u : 0u};
      gather(c, &kc, 1, &kv);
   } else if (cv.k == VK_REG) {
      struct val z = {.k = VK_CONST, .v = 0}, o = {.k = VK_CONST, .v = 1};
      unsigned rz, ro, rc;
      gather(c, &cv, 1, &rc);
      gather(c, &z, 1, &rz);
      gather(c, &o, 1, &ro);
      if (c->failed)
         return;
      kv = agx3_new_vreg(c->f);
      /* (cond == 0) ? 0 : 1 (the b32csel form of frag_discard); a negated condition register swaps the arms */
      EMIT(c, 12290, OP_D(kv), OP_I(0), OP_I(0xc), OP_S(rc), OP_I(0), OP_I(0), OP_S(cv.neg ? ro : rz), OP_I(0), OP_S(cv.neg ? rz : ro), OP_I(0));
   } else {
      unsup(c, "discard with a condition that is not a register (value kind %d)", (int)cv.k);
      return;
   }
   if (c->failed)
      return;
   unsigned M = agx3_new_vreg(c->f);
   EMIT(c, 610, OP_DL(M), OP_I(0), OP_SL(kv), OP_I(0));
   EMIT(c, 575, OP_DH(M), OP_I(0));
   const unsigned fu = c->ps_img ? 18 : 0;     /* oracle uavdisc: U18/4, behind the image-store windows of its two stores (the depth frame's U16/8) */
   EMIT(c, 612, OP_U(fu, 4), OP_I(0), OP_I(0), OP_S(M), OP_I(0));
   if (!c->ps_pixwait) {
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
      c->ps_pixwait = true;
   }
   EMIT(c, 14347, OP_I(0), OP_U(fu, 4), OP_I(0x10));
   c->f->ps_discard = true;
   c->uavdisc = true;
}

static void frag_discard(struct ctx *c, nir_intrinsic_instr *in)
{
   nir_def *cd = in->src[0].ssa;
   nir_instr *pi = nir_def_instr(cd);
   /* dxc -Od: `ine32 (ine32 (flt32 a, c), 0), 0`: a 32-bit boolean compared with 0 is the boolean */
   while (pi->type == nir_instr_type_alu && (nir_instr_as_alu(pi)->op == nir_op_ine32 || nir_instr_as_alu(pi)->op == nir_op_ine) && nir_src_is_const(nir_instr_as_alu(pi)->src[1].src) &&
          nir_src_comp_as_uint(nir_instr_as_alu(pi)->src[1].src, nir_instr_as_alu(pi)->src[1].swizzle[0]) == 0 && nir_def_instr(nir_instr_as_alu(pi)->src[0].src.ssa)->type == nir_instr_type_alu) {
      nir_alu_instr *q = nir_instr_as_alu(nir_def_instr(nir_instr_as_alu(pi)->src[0].src.ssa));
      if (q->op != nir_op_ine32 && q->op != nir_op_ine && q->op != nir_op_flt32 && q->op != nir_op_flt)
         break;
      pi = &q->instr;
   }
   if (agx3_opts.ps_uav_side && !agx3_opts.ps_uav_early && !agx3_opts.ms && !c->depth && !c->loop_level && !c->blend_tile && !c->f->ps_discard) {
      frag_discard_uav(c, cd);
      return;
   }
   if (c->depth || c->loop_level || c->blend_tile || agx3_opts.frag_tail && !c->ps_gentex) {
      unsup(c, "discard inside control flow, in a blending program or with the fs_tex template (Apple's frame sits at the top level of a plain / general-texture program)");
      return;
   }
   if (c->f->ps_discard || agx3_opts.smask) {
      unsup(c, "a second discard in one pixel shader, or a discard with the sample-mask frame (one coverage frame per program has a capture)");
      return;
   }
   if (agx3_opts.ms) {
      if (g_a2c_kill && cd == g_a2c_kill)
         frag_a2c_ms(c, g_a2c_alpha);
      else
         frag_discard_ms(c, cd);
      return;
   }
   uint32_t k = 0, code = 0;
   bool alpha = pi->type == nir_instr_type_alu && (nir_instr_as_alu(pi)->op == nir_op_flt || nir_instr_as_alu(pi)->op == nir_op_flt32) && nir_src_is_const(nir_instr_as_alu(pi)->src[1].src) &&
                !nir_src_is_const(nir_instr_as_alu(pi)->src[0].src);
   if (alpha) {
      k = (uint32_t)nir_src_comp_as_uint(nir_instr_as_alu(pi)->src[1].src, nir_instr_as_alu(pi)->src[1].swizzle[0]);
      alpha = agx3_fp8_code(k, &code);
   }
   unsigned a;
   if (alpha) {
      struct val av = srcval(c, nir_instr_as_alu(pi), 0);
      if (c->failed)
         return;
      gather(c, &av, 1, &a);
   } else {
      /* section 19: any other condition (a uniform cutoff, a combined / if-converted condition, the `kill` of the general lowering in agx3c_frag.c): the boolean becomes the float
       * keep = cond ? 0.0 : 1.0 and the captured alpha-test frame kills where keep < 0.5 (Apple's if-converted frames of ps_discard_if / ps_discard_cb also end in the one op10713-family
       * select of the coverage half; the float detour keeps our frame byte-for-byte the hardware-passed one) */
      struct val cv = *valp(c, cd, 0);
      k = 0x3f000000u;
      if (!agx3_fp8_code(k, &code)) {
         unsup(c, "internal: 0.5 is not an 8-bit float immediate");
         return;
      }
      if (cv.k == VK_CONST) {
         struct val kv = {.k = VK_CONST, .v = cv.v ? 0u : 0x3f800000u};
         gather(c, &kv, 1, &a);
      } else {
         if (cv.k != VK_REG) {      /* a boolean (0 / 1) or a 32-bit boolean phi (0 / ~0): both are tested against 0 */
            unsup(c, "discard with a condition that is not a register (value kind %d)", (int)cv.k);
            return;
         }
         struct val z = {.k = VK_CONST, .v = 0}, o = {.k = VK_CONST, .v = 0x3f800000u};
         unsigned rz, ro, rc;
         gather(c, &cv, 1, &rc);
         gather(c, &z, 1, &rz);
         gather(c, &o, 1, &ro);
         if (c->failed)
            return;
         a = agx3_new_vreg(c->f);
         /* (cond == 0) ? 1.0 : 0.0 (the b32csel form of isel_alu); a negated condition register swaps the arms */
         EMIT(c, 12290, OP_D(a), OP_I(0), OP_I(0xc), OP_S(rc), OP_I(0), OP_I(0), OP_S(cv.neg ? rz : ro), OP_I(0), OP_S(cv.neg ? ro : rz), OP_I(0));
      }
   }
   if (c->failed)
      return;
   unsigned T = agx3_new_vreg(c->f), M = agx3_new_vreg(c->f), Z = agx3_new_vreg(c->f);
   /* INTEGRATION 026: the fourth source of op10713 is the half 0x0100, not 0. Apple's captures read it from the pipeline's constant block (the word the ESL loads from
    * D-heap +0x160: 0x00000100 in g_c_discard (U7/2) and in g_c_discard_vary (U3/2); the "cut.y = 0" reading of CAPTURE-G-COMPILER 8.3 was wrong). With 0 (U8 = 0 in 018,
    * op575 #0 in 020) the M5 discarded every pixel (M2-PREP 62 / 65): the half is the value the select gives a pixel that is KEPT. Here: ldimm Z = 0x100, Z.L is the operand
    * (register-half form of the fourth source: gpudb rows of 10713 RL / RH). Z is set before T / M: a half write ends a value's live range in the allocator (build_ifg). */
   EMIT(c, 12715, OP_D(Z), OP_I(0), OP_I(AGX3_PS_DISCARD_KEEP));
   EMIT(c, 14981, OP_DL(T), OP_I(0), OP_SR(SR_INSTVAL), OP_I(0));
   EMIT(c, 11089, OP_DH(T), OP_I(0), OP_I(0), OP_SL(T), OP_I(0x400));
   EMIT(c, 11095, OP_DL(M), OP_I(0), OP_SL(T), OP_I(0), OP_SH(T), OP_I(0x400));
   EMIT(c, 10713, OP_DH(M), OP_I(0), OP_I(0x1), OP_S(a), OP_I(0), OP_I(code), OP_I(0), OP_SL(Z), OP_I(0));
   EMIT(c, 612, OP_U(0, 4), OP_I(0), OP_I(0), OP_S(M), OP_I(0));
   if (!c->ps_pixwait) {
      EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
      c->ps_pixwait = true;
   }
   EMIT(c, 14764, OP_I(0), OP_I(0), OP_I(1));
   EMIT(c, 14347, OP_I(0), OP_U(0, 4), OP_I(0x10));
   EMIT(c, 14763, OP_I(0), OP_I(1));
   c->discard_rel_blk = 0;
   c->discard_rel_ins = c->f->blocks[0].n - 1;
   c->f->ps_discard = true;
}

static void isel_intrinsic(struct ctx *c, nir_intrinsic_instr *in)
{
   if (((!c->frag && !c->vert) || c->ps_img) && (in->intrinsic == nir_intrinsic_image_deref_load || in->intrinsic == nir_intrinsic_image_deref_store ||
                                in->intrinsic == nir_intrinsic_image_deref_atomic || in->intrinsic == nir_intrinsic_image_deref_atomic_swap)) {
      isel_image_cs(c, in);
      return;
   }
   switch (in->intrinsic) {
   case nir_intrinsic_load_global_invocation_id:
   case nir_intrinsic_load_workgroup_id:
   case nir_intrinsic_load_local_invocation_id:
   case nir_intrinsic_load_workgroup_size: {
      unsigned base = in->intrinsic == nir_intrinsic_load_global_invocation_id ? SR_TP_IN_GRID_X
                      : in->intrinsic == nir_intrinsic_load_workgroup_id ? SR_TG_X
                      : in->intrinsic == nir_intrinsic_load_local_invocation_id ? SR_LOCAL_X : SR_TG_X_SIZE;
      if (in->def.bit_size != 32 || in->def.num_components != 3) {
         unsup(c, "%s with %u x %u bits", nir_intrinsic_infos[in->intrinsic].name,
               in->def.num_components, in->def.bit_size);
         return;
      }
      for (unsigned k = 0; k < 3; k++)
         *valp(c, &in->def, k) = (struct val){.k = VK_SR, .v = base + k};
      return;
   }
   case nir_intrinsic_load_local_invocation_index:
      *valp(c, &in->def, 0) = (struct val){.k = VK_SR, .v = SR_LIN_ID};
      return;
   case nir_intrinsic_load_num_workgroups:
      unsup(c, "load_num_workgroups (SR_TG_DISP_*_SIZE: the reference says threadgroups-per-grid, but the hardware kernel g5_sr_tgdisp_x read 64 for a grid of "
               "one 64-thread group; docs/INTERP-GAPS.md section 2: question: what do the SR_TG_DISP_* registers hold?)");
      return;
   case nir_intrinsic_load_push_constant: {
      /* S6 (requests R1 / R2 answered): kernel arguments are 32-bit words at constant byte offsets 4 * j; word j lives in the raw pointer-table slot first + j / 2,
       * low word first (U(2k) = low, U(2k+1) = high), k >= 2; at most 6 raw slots (ktabx limit nbuf <= 8) */
      if (!nir_src_is_const(in->src[0])) {
         unsup(c, "load_push_constant with a non-constant offset (the arguments are uniform words addressed at compile time)");
         return;
      }
      uint32_t off = nir_src_as_uint(in->src[0]);
      if (in->def.bit_size != 32 || (off & 3)) {
         unsup(c, "load_push_constant of %u bits at byte offset %u (only aligned 32-bit argument words are modelled: question R2b: sub-word arguments)", in->def.bit_size, off);
         return;
      }
      for (unsigned k = 0; k < in->def.num_components; k++) {
         unsigned j = off / 4 + k;
         if (j >= 12) {
            unsup(c, "kernel argument word %u: only 12 argument words fit the raw pointer-table slots 2..7", j);
            return;
         }
         *valp(c, &in->def, k) = (struct val){.k = VK_ARG, .v = j};
         if (j + 1 > c->f->arg_words)
            c->f->arg_words = j + 1;
      }
      return;
   }
   case nir_intrinsic_load_kernel_input:
      unsup(c, "%s %s", nir_intrinsic_infos[in->intrinsic].name, R2_NOTE);
      return;
   case nir_intrinsic_load_ubo: {
      /* gaps item 2: a constant buffer is the 64-bit VA in the uniform pair U(2 * slot)/8, read with the device-load forms of the storage-buffer path (agx3_binding.h).
       * Graphics: CBV bN = slot 1 + N, vertex stage only (the preloaded fragment uniform window has no capture, Q24.2).
       * Compute (coverage pass): the constant buffer is one more buffer slot of the kernel's pointer table, numbered like a storage buffer (the binding the front end gave it, see
       * agx3c_key.compact_slots): the load is the same device load as load_ssbo, whose form is hardware-proven. The slot contract (which slot holds which CBV VA) is the UMD's: U. */
      unsigned slot, n = in->def.num_components;
      if (!nir_src_is_const(in->src[0])) {
         unsup(c, "load_ubo with an indirect constant-buffer index (arrays of constant buffers)");
         return;
      }
      unsigned bind = nir_src_as_uint(in->src[0]);
      if (c->frag && c->ps_img && bind == AGX3_PS_IMGST_UBO) {
         slot = c->u_tex / 2;          /* PSIMGSZ: a word of the read-state array of the RW textures: the device load U<u_tex>/8 + 32 * k + 4 * word */
      } else if (c->frag && bind == AGX3_PS_TSTATE_UBO) {
         slot = AGX3_PS_TEX_SLOT;      /* TEXOPS: a word of the texture-state array (agx3_binding.h AGX3_PS_TSTATE_UBO): the device load U0/8 + 32 * t + 4 * word */
      } else if (c->frag) {
         /* pixel stage: the VA pair is in the fragment window U4/8, U6/8 (agx3_binding.h, U: no capture of a fragment buffer read, settled by g_c_fsbuf); BINDLIM: b2..b13 = U8/8..U30/8 (the 32-word window) */
         if (bind >= AGX3_BL_CBV_SLOTS) {
            unsup(c, "constant buffer b%u in a pixel shader (the contract has %u pixel CBV slots, agx3_binding.h)", bind, AGX3_PS_CBV_SLOTS);
            return;
         }
         if (agx3_opts.frag_uniform_consts) {
            unsup(c, "a constant buffer together with --frag-consts uniform (both want the fragment uniform window)");
            return;
         }
         slot = AGX3_PS_CBV_BUFFER_SLOT(bind);
         if (c->ps_img) {
            slot += agx3_ps_img_cells();                                 /* CAPIMPL5: b<m> = cell m + 2, U(8 + 2m)/8 (agx3_binding.h AGX3_PS_IMG_*); G7IMPLB2: one cell less per dropped pair */
            if (bind + agx3_ps_img_cells() >= AGX3_BL_CBV_SLOTS) {
               unsup(c, "constant buffer b%u of a pixel shader with RW textures (b0..b11 in the 32-word window)", bind);
               return;
            }
         }
      } else if (c->vert) {
         if (bind >= AGX3_BL_CBV_SLOTS) {
            unsup(c, "constant buffer b%u (the contract has %u CBV slots, agx3_binding.h)", bind, AGX3_BL_CBV_SLOTS);
            return;
         }
         slot = bind < AGX3_VS_CBV_SLOTS ? AGX3_CBV_BUFFER_SLOT(bind) : AGX3_BL_VS_CBV_BUFFER_SLOT(bind);   /* BINDLIM: b3.. behind U8 / U9 (first vertex, base instance) */
         if (c->vtex) {
            slot += 2;                                                   /* CAPIMPL2 (g4_vtex_vb C): the texture pairs U0..U3 come first */
            if (2 * slot + 1 >= AGX3_BL_UNI_WORDS) {
               unsup(c, "constant buffer b%u of a vertex program that samples (its pair would be U%u/8, past the 32-word window)", bind, 2 * slot);
               return;
            }
         }
      } else {
         if (bind + c->slot0 > 7) {
            unsup(c, "constant buffer slot %u in a compute kernel (at most 8 pointer-table slots, %u of them descriptor pairs)", bind + c->slot0, c->slot0);
            return;
         }
         slot = bind + c->slot0;
      }
      if (n == 3 && in->def.bit_size == 32) {
         const unsigned used = nir_def_components_read(&in->def);   /* CSSORT4 (DEADLD): see load_ssbo below */
         for (unsigned k = 0; k < 3 && !c->failed; k++)
            if (used & (1u << k))
               load_one(c, in, slot, 1, k, 4 * k);
         return;
      }
      load_one(c, in, slot, n, 0, 0);
      return;
   }
   case nir_intrinsic_load_ssbo: {
      unsigned slot, n = in->def.num_components;
      if (!const_slot(c, in, &slot))
         return;
      if (n == 3 && in->def.bit_size == 32) {          /* no vec3 form in any hardware kernel: three scalar loads */
         /* CSSORT4 (DEADLD): a component nothing reads gets no load.  Its result register was dead, so the allocator gave it the register of a live load; the loads share one
          * token and complete in no fixed order, so the dead load could land after the live one (MatrixTranspose of the D3D11 ComputeShaderSort sample: g_iWidth read back wrong with
          * many groups in flight, cssortprobe trbig 128x128). */
         const unsigned used = nir_def_components_read(&in->def);
         for (unsigned k = 0; k < 3 && !c->failed; k++)
            if (used & (1u << k))
               load_one(c, in, slot, 1, k, 4 * k);
         return;
      }
      load_one(c, in, slot, n, 0, 0);
      return;
   }
   case nir_intrinsic_load_global:
   case nir_intrinsic_load_global_constant:
   case nir_intrinsic_load_global_2x32:
      global_access(c, in, false);
      return;
   case nir_intrinsic_store_global:
   case nir_intrinsic_store_global_2x32:
      global_access(c, in, true);
      return;
   case nir_intrinsic_store_ssbo: {
      unsigned slot, n = in->src[0].ssa->num_components;
      if (nir_intrinsic_write_mask(in) != (1u << n) - 1) {
         unsup(c, "store_ssbo with a partial write mask");
         return;
      }
      if (!const_slot(c, in, &slot))
         return;
      if (n == 3 && in->src[0].ssa->bit_size == 32) {
         for (unsigned k = 0; k < 3 && !c->failed; k++)
            store_one(c, in, slot, 1, k, 4 * k);
         return;
      }
      store_one(c, in, slot, n, 0, 0);
      return;
   }
   case nir_intrinsic_ssbo_atomic: {
      unsigned slot, code, idx;
      uint32_t imm;
      const bool res = !list_is_empty(&in->def.uses);
      const bool xchg = nir_intrinsic_atomic_op(in) == nir_atomic_op_xchg;
      if (!const_slot(c, in, &slot))
         return;
      if (in->def.bit_size != 32 || !(xchg ? (code = 2, true) : atomic_code(nir_intrinsic_atomic_op(in), &code))) {
         unsup(c, "ssbo atomic (NIR op %d) on %u bits (hardware kernels g3_atoml_* show add / min / max / and / or / xor on 32 bits; exchange and compare-exchange ids "
                  "have no kernel that passed per lane, floating-point add none)", (int)nir_intrinsic_atomic_op(in), in->def.bit_size);
         return;
      }
      struct val dv = *valp(c, in->src[2].ssa, 0);
      unsigned data;
      if (dv.k == VK_NONE || dv.b) {
         unsup(c, dv.b ? "atomic on a boolean" : "internal: atomic data has no value");
         return;
      }
      if (dv.k == VK_SR) {
         unsigned r = fresh_rld(c, dv.v);
         data = agx3_new_vreg(c->f);
         EMIT(c, 11079, OP_D(data), OP_I(0), OP_I(0), OP_S(r), OP_I(0));
      } else
         gather(c, &dv, 1, &data);
      if (!addr_operands(c, in, 1, 2, 0, 0, &idx, &imm))
         return;
      if (res || xchg) {       /* the exchange without a result is not a captured form: it takes the result form with an unused destination */
         unsigned d = agx3_new_vreg(c->f);
         EMIT(c, 10962, OP_D(d), OP_I(0), OP_I(0x20040200 | code), OP_U(2 * slot, 8), OP_I(0), OP_S(idx), OP_I(0), OP_I(imm), OP_I(4), OP_S(data), OP_I(0));
         if (res)
            *valp(c, &in->def, 0) = (struct val){.k = VK_REG, .v = d};
         return;
      }
      EMIT(c, 10914, OP_I(0), OP_I(0x20040200 | code), OP_U(2 * slot, 8), OP_I(0), OP_S(idx), OP_I(0), OP_I(imm), OP_I(4), OP_S(data), OP_I(0));
      return;
   }
   case nir_intrinsic_shared_atomic: {
      /* section 14: per-lane threadgroup atomic (op12636), Apple's code even where lanes collide (GenerateHistogram / hist_atomic: no reduction, CAPTURE-G-COMPILER.md 12 item 2 (a)).
       * Section 17: every code of atomic_code without a result (oracle rows capg_rows_tga2.tsv: umin 4, imin 5, umax 6, imax 7, and 8, xor a besides add / or); with a result op12668
       * (`R<d>, #flags | token << 20, #ctrl, U/2, ...`, an rld-type producer: tokens 1..7) for add 0, exchange 2, umax 6, or 9 (the codes the rows have). Index in 32-bit elements;
       * a constant offset is added to the index (addr_operands with lim 0). */
      unsigned code, idx, data;
      uint32_t imm;
      nir_atomic_op aop = nir_intrinsic_atomic_op(in);
      bool res = !list_is_empty(&in->def.uses);
      bool okc = aop == nir_atomic_op_xchg ? (code = 2, true) : atomic_code(aop, &code);
      if (in->def.bit_size != 32 || !okc || (!res && code == 2)) {
         unsup(c, "shared atomic (NIR op %d) on %u bits%s: op12636 has rows for codes 0 / 4..a, op12668 (with a result) for 0 / 2 / 6 / 9 only", (int)aop, in->def.bit_size, res ? " with a result" : "");
         return;
      }
      struct val dv = *valp(c, in->src[1].ssa, 0);
      if (dv.k == VK_NONE || dv.b) {
         unsup(c, dv.b ? "atomic on a boolean" : "internal: atomic data has no value");
         return;
      }
      if (dv.k == VK_SR) {
         unsigned r = fresh_rld(c, dv.v);
         data = agx3_new_vreg(c->f);
         EMIT(c, 11079, OP_D(data), OP_I(0), OP_I(0), OP_S(r), OP_I(0));
      } else
         gather(c, &dv, 1, &data);
      if (!addr_operands(c, in, 0, 2, 0, 0, &idx, &imm))
         return;
      if (imm) {
         unsup(c, "shared atomic with a constant element offset (%u): op12636 has no row with a non-zero offset field", imm);
         return;
      }
      const struct agx3_op ub = {.kind = OPK_UNI, .v = 0, .off = 2, .imm = 2};
      if (res) {
         unsigned d = agx3_new_vreg(c->f);
         EMIT(c, 12668, OP_D(d), OP_I(0), OP_I(0x20040200 | code), ub, OP_I(0), OP_SL(idx), OP_I(0), OP_I(0), OP_I(4), OP_S(data), OP_I(0));
         *valp(c, &in->def, 0) = (struct val){.k = VK_REG, .v = d};
      } else
         EMIT(c, 12636, OP_I(0), OP_I(0x20040200 | code), ub, OP_I(0), OP_SL(idx), OP_I(0), OP_I(0), OP_I(4), OP_S(data), OP_I(0));
      c->f->tg_base = true;
      return;
   }
   case nir_intrinsic_shared_atomic_swap: {
      /* GG5SPEC A.4 (AGX3C_GG_CSATOM): threadgroup compare-exchange with a result = op12669 (oracle row capg_rows_gg5.tsv), data = the (compare, new) pair */
      unsigned idx, pair, r[2];
      uint32_t imm;
      if (in->def.bit_size != 32 || nir_intrinsic_atomic_op(in) != nir_atomic_op_cmpxchg) {   /* SHXCHGNR (UAVCS C2b, vkd3d tgsm :462): an unused result takes the with-result form, the register is discarded */
         unsup(c, "shared atomic swap (NIR op %d) on %u bits: only a 32-bit compare-exchange with a result (op12669, AGX_GG_CSATOM) has an oracle form", (int)nir_intrinsic_atomic_op(in), in->def.bit_size);
         return;
      }
      for (unsigned k = 0; k < 2; k++) {
         struct val dv = *valp(c, in->src[1 + k].ssa, 0);
         if (dv.k == VK_NONE || dv.b) {
            unsup(c, dv.b ? "atomic on a boolean" : "internal: atomic data has no value");
            return;
         }
         if (dv.k == VK_SR) {
            unsigned t = fresh_rld(c, dv.v);
            r[k] = agx3_new_vreg(c->f);
            EMIT(c, 11079, OP_D(r[k]), OP_I(0), OP_I(0), OP_S(t), OP_I(0));
         } else
            gather(c, &dv, 1, &r[k]);
      }
      pair = new_tuple(c, 2);
      {
         struct agx3_op qo[3] = { OP_DT(pair, 2), OP_S(r[1]), OP_S(r[0]) };   /* S5W1: the hardware pair is (new, compare): Apple k_atomret_dyn / k_tgatom, ktab g3_atom_cmpx / g3_tg_cmpx (the NIR sources are compare, new) */
         emit_ops(c, AGX3_ID_QBUILD, qo, 3);
      }
      if (!addr_operands(c, in, 0, 2, 0, 0, &idx, &imm))
         return;
      if (imm) {
         unsup(c, "shared atomic with a constant element offset (%u)", imm);
         return;
      }
      const struct agx3_op ub = {.kind = OPK_UNI, .v = 0, .off = 2, .imm = 2};
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, 12669, OP_D(d), OP_I(0), OP_I(0x20040203), ub, OP_I(0), OP_SL(idx), OP_I(0), OP_I(0), OP_I(4), OP_ST(pair, 2), OP_I(0));
      *valp(c, &in->def, 0) = (struct val){.k = VK_REG, .v = d};
      c->f->tg_base = true;
      return;
   }
   case nir_intrinsic_load_shared: {
      unsigned idx;
      uint32_t imm;
      unsigned nc = in->def.num_components;
      if (agx3_opts.tg_apple && in->def.bit_size == 32 && (nc == 2 || nc == 4)) {
         /* section 16: the vector forms op13249 / op13273 (pair / quad destination, the op13237 operands; capg_rows_tgv.tsv), from nir_opt_load_store_vectorize (agx3c_pipeline.c) */
         if (!addr_operands(c, in, 0, 2, AGX3_TG_IMM_MAX, 0, &idx, &imm))
            return;
         unsigned q = new_tuple(c, nc);
         EMIT(c, nc == 2 ? 13249 : 13273, OP_DT(q, nc), OP_I(0), OP_I(nc == 2 ? 0x20000832 : 0x200008f2), (struct agx3_op){.kind = OPK_UNI, .v = 0, .off = 2, .imm = 2}, OP_I(0), OP_SL(idx), OP_I(0), OP_I(imm), OP_I(4));
         c->f->tg_base = true;
         for (unsigned k = 0; k < nc; k++)
            *valp(c, &in->def, k) = (struct val){.k = VK_REG, .v = q, .tup = 1, .comp = k};
         return;
      }
      if (in->def.bit_size != 32 || in->def.num_components != 1) {
         unsup(c, "load_shared of %u x %u bits (hardware kernels g3_tg_* show 32-bit scalars)", in->def.num_components, in->def.bit_size);
         return;
      }
      if (!addr_operands(c, in, 0, 2, agx3_opts.tg_apple ? AGX3_TG_IMM_MAX : 0, 0, &idx, &imm))
         return;
      unsigned d = agx3_new_vreg(c->f);
      if (agx3_opts.tg_apple) {        /* section 15: Apple's form, base = the threadgroup base word U<k>/2 (fix_tgbase), index in 32-bit elements, constant byte offset in the instruction */
         EMIT(c, 13237, OP_D(d), OP_I(0), OP_I(0x20000812), (struct agx3_op){.kind = OPK_UNI, .v = 0, .off = 2, .imm = 2}, OP_I(0), OP_SL(idx), OP_I(0), OP_I(imm), OP_I(4));
         c->f->tg_base = true;
      } else if (agx3_opts.precedent_off)
         EMIT(c, 13237, OP_D(d), OP_I(0), OP_I(0x20000812), OP_I(0), OP_I(0), OP_SL(idx), OP_I(0), OP_I(imm), OP_I(4));
      else
         EMIT(c, 13231, OP_D(d), OP_I(0), OP_I(0x20000812), OP_I(0), OP_SL(idx), OP_I(0), OP_I(imm), OP_I(4));
      *valp(c, &in->def, 0) = (struct val){.k = VK_REG, .v = d};
      return;
   }
   case nir_intrinsic_store_shared: {
      unsigned idx, data;
      uint32_t imm;
      nir_def *src = in->src[0].ssa;
      if (src->bit_size != 32 || src->num_components != 1 || nir_intrinsic_write_mask(in) != 1) {
         unsup(c, "store_shared of %u x %u bits (hardware kernels g3_tg_* show 32-bit scalars)", src->num_components, src->bit_size);
         return;
      }
      struct val dv = *valp(c, src, 0);
      if (dv.k == VK_NONE || dv.b) {
         unsup(c, dv.b ? "storing a boolean to shared memory" : "internal: store data has no value");
         return;
      }
      if (dv.k == VK_SR) {
         unsigned r = fresh_rld(c, dv.v);
         data = agx3_new_vreg(c->f);
         EMIT(c, 11079, OP_D(data), OP_I(0), OP_I(0), OP_S(r), OP_I(0));
      } else
         gather(c, &dv, 1, &data);
      if (!addr_operands(c, in, 1, 2, agx3_opts.tg_apple ? AGX3_TG_IMM_MAX : 0, 0, &idx, &imm))
         return;
      if (agx3_opts.tg_apple) {
         EMIT(c, 14209, OP_S(data), OP_I(0), OP_I(0x20000812), (struct agx3_op){.kind = OPK_UNI, .v = 0, .off = 2, .imm = 2}, OP_I(0), OP_SL(idx), OP_I(0), OP_I(imm), OP_I(4));
         c->f->tg_base = true;
      } else if (agx3_opts.precedent_off)
         EMIT(c, 14209, OP_S(data), OP_I(0), OP_I(0x20000812), OP_I(0), OP_I(0), OP_SL(idx), OP_I(0), OP_I(imm), OP_I(4));
      else
         EMIT(c, 14203, OP_S(data), OP_I(0), OP_I(0x20000812), OP_I(0), OP_SL(idx), OP_I(0), OP_I(imm), OP_I(4));
      return;
   }
   case nir_intrinsic_ssbo_atomic_swap: {
      /* GG5SPEC A.2 (AGX3C_GG_CSATOM): compare-exchange = op10963 with a result / op10915 without (oracle rows capg_rows_gg5.tsv), the (compare, new) pair in consecutive registers */
      unsigned slot, idx, pair, r[2];
      uint32_t imm;
      if (!const_slot(c, in, &slot))
         return;
      if (in->def.bit_size != 32 || nir_intrinsic_atomic_op(in) != nir_atomic_op_cmpxchg) {
         unsup(c, "ssbo atomic swap (NIR op %d) on %u bits: only a 32-bit compare-exchange has an oracle form", (int)nir_intrinsic_atomic_op(in), in->def.bit_size);
         return;
      }
      for (unsigned k = 0; k < 2; k++) {
         struct val dv = *valp(c, in->src[2 + k].ssa, 0);
         if (dv.k == VK_NONE || dv.b) {
            unsup(c, dv.b ? "atomic on a boolean" : "internal: atomic data has no value");
            return;
         }
         if (dv.k == VK_SR) {
            unsigned t = fresh_rld(c, dv.v);
            r[k] = agx3_new_vreg(c->f);
            EMIT(c, 11079, OP_D(r[k]), OP_I(0), OP_I(0), OP_S(t), OP_I(0));
         } else
            gather(c, &dv, 1, &r[k]);
      }
      pair = new_tuple(c, 2);
      {
         struct agx3_op qo[3] = { OP_DT(pair, 2), OP_S(r[1]), OP_S(r[0]) };   /* S5W1: the hardware pair is (new, compare): Apple k_atomret_dyn / k_tgatom, ktab g3_atom_cmpx / g3_tg_cmpx (the NIR sources are compare, new) */
         emit_ops(c, AGX3_ID_QBUILD, qo, 3);
      }
      if (!addr_operands(c, in, 1, 2, 0, 0, &idx, &imm))
         return;
      if (!list_is_empty(&in->def.uses)) {
         unsigned d = agx3_new_vreg(c->f);
         EMIT(c, 10963, OP_D(d), OP_I(0), OP_I(0x20040203), OP_U(2 * slot, 8), OP_I(0), OP_S(idx), OP_I(0), OP_I(imm), OP_I(4), OP_ST(pair, 2), OP_I(0));
         *valp(c, &in->def, 0) = (struct val){.k = VK_REG, .v = d};
      } else
         EMIT(c, 10915, OP_I(0), OP_I(0x20040203), OP_U(2 * slot, 8), OP_I(0), OP_S(idx), OP_I(0), OP_I(imm), OP_I(4), OP_ST(pair, 2), OP_I(0));
      return;
   }
   case nir_intrinsic_barrier: {
      /* only the workgroup barrier over threadgroup memory has hardware kernels (op466 #0x1114: g3_tg_rev_*, g3_tg_add); #0x109a (device memory) is
       * capture_seen only */
      unsigned modes = nir_intrinsic_memory_modes(in);
      const unsigned devm = nir_var_mem_ssbo | nir_var_mem_global | nir_var_image;
      if ((modes & devm) && !(modes & ~(devm | nir_var_mem_shared)) &&
          (nir_intrinsic_execution_scope(in) == SCOPE_WORKGROUP || nir_intrinsic_execution_scope(in) == SCOPE_NONE)) {
         /* GG5SPEC A.5 (oracle k_bar_dev / k_bar_all): device memory = op466 #0x109a, then #0x1114 when shared memory is in the modes; a memory-only fence (DeviceMemoryBarrier) is the
          * same instruction */
         if (nir_intrinsic_execution_scope(in) == SCOPE_WORKGROUP && !(c->loop_level ? c->depth == c->cur_loop_n : c->depth <= 3)) {
            unsup(c, "barrier inside an if scope inside a loop or at nest %u (Apple's code has it at nest 1..3 and directly in a loop body)", c->depth);
            return;
         }
         EMIT(c, 466, OP_I(0), OP_I(0x109a), OP_I(0));
         if (modes & nir_var_mem_shared)
            EMIT(c, 466, OP_I(0), OP_I(0x1114), OP_I(0));
         c->used_barrier = true;
         return;
      }
      if (nir_intrinsic_execution_scope(in) != SCOPE_WORKGROUP || (modes & ~nir_var_mem_shared)) {
         unsup(c, "barrier with execution scope %d and memory modes 0x%x (only a workgroup barrier over shared memory has a hardware kernel; "
                  "op466 #0x109a for device memory is capture_seen only)", (int)nir_intrinsic_execution_scope(in), modes);
         return;
      }
      /* Apple's code (oracle corpus O) issues the barrier inside if scopes up to three deep (GenerateMips*: each `if (NumMipLevels == k) return;` opens one more scope around the rest,
       * barriers at nest 1, 2, 3) and directly in a loop body (cs_matmul, red_minmax, Bitonic*PreSort: between the loop push and its back edge, no if scope open around it).
       * HLSL requires uniform control flow around a barrier. */
      bool ok_place = c->loop_level ? c->depth == c->cur_loop_n : c->depth <= 3;
      if (!ok_place) {
         unsup(c, "barrier inside an if scope inside a loop or at nest %u (Apple's code has it at nest 1..3 and directly in a loop body)", c->depth);
         return;
      }
      EMIT(c, 466, OP_I(0), OP_I(0x1114), OP_I(0));
      c->used_barrier = true;
      return;
   }
   default:
      if (c->frag) {
         frag_intrinsic(c, in);
         return;
      }
      if (c->vert) {
         vert_intrinsic(c, in);
         return;
      }
      unsup(c, "intrinsic %s", nir_intrinsic_infos[in->intrinsic].name);
      return;
   }
}

/* ---- ALU ---- */
static bool nobool(struct ctx *c, nir_alu_instr *alu, const struct val *v, unsigned n)
{
   for (unsigned k = 0; k < n; k++)
      if (v[k].b) {
         unsup(c, "boolean value used as an integer by %s (hardware compares give 0/1, NIR's true is ~0)",
               nir_op_infos[alu->op].name);
         return false;
      }
   return true;
}

static unsigned amount31(struct ctx *c, struct val b)
{
   if (b.k == VK_CONST)
      return mat_const(c, b.v & 31);
   unsigned rb;
   gather(c, &b, 1, &rb);
   unsigned k = mat_const(c, 31), d = agx3_new_vreg(c->f);
   EMIT(c, 443, OP_D(d), OP_I(0), OP_S(rb), OP_I(0), OP_S(k), OP_I(0));
   return d;
}

static const struct { nir_op op; unsigned cc; bool swap; } cmps[] = {
   {nir_op_ieq32, 0xc, false}, {nir_op_ine32, 0xc, true},
   {nir_op_ilt32, 0xd, false}, {nir_op_ige32, 0xd, true},
   {nir_op_ult32, 0x9, false}, {nir_op_uge32, 0x9, true},
};

/* fix pass 1: a compare that needs the negated sense (!=, >=) is emitted as the positive compare with the result immediates #1, #0; when every use of the result is an `if` condition or the
 * selector of a b32csel, that use flips its own sense (condition code a <-> c of the flag compare, the two value operands of op12290 swapped) and nothing is spent; otherwise the result is
 * xor-ed with 1 */
static bool neg_aware_uses(nir_def *d)
{
   nir_foreach_use(u, d) {
      nir_instr *p = nir_src_use_instr(u);
      if (p->type != nir_instr_type_alu)
         return false;
      nir_alu_instr *a = nir_instr_as_alu(p);
      if (a->op != nir_op_b32csel || u != &a->src[0].src)
         return false;
   }
   return true;
}

static void set_reg(struct ctx *c, nir_alu_instr *alu, unsigned v, bool is_bool)
{
   *valp(c, &alu->def, 0) = (struct val){.k = VK_REG, .b = is_bool, .v = v};
}

/* ---- S5: conversions between 8 / 16 / 32 bits (sub-word memory) ----
 * A sub-word SSA value lives in the low half of a register (a load into `RnL`) or is the low bits of a 32-bit register (a truncation): only its low
 * `sub` bits mean anything. u2u32 masks (op443), i2i32 of 16 bits is op11084 (g3_i16_sx), of 8 bits shl 24 + ashr 24 (op15311 + op16957: g3_i8_sx).
 * Arithmetic on sub-word values is refused: convert to 32 bits first. */
static bool isel_convert(struct ctx *c, nir_alu_instr *alu)
{
   bool sgn;
   switch (alu->op) {
   case nir_op_u2u8: case nir_op_u2u16: case nir_op_u2u32: sgn = false; break;
   case nir_op_i2i8: case nir_op_i2i16: case nir_op_i2i32: sgn = true; break;
   default: return false;
   }
   unsigned db = alu->def.bit_size, sb = alu->src[0].src.ssa->bit_size;
   if (alu->def.num_components != 1 || (db != 8 && db != 16 && db != 32) || (sb != 8 && sb != 16 && sb != 32)) {
      unsup(c, "%s with %u components, %u -> %u bits", nir_op_infos[alu->op].name, alu->def.num_components, sb, db);
      return true;
   }
   struct val v = srcval(c, alu, 0);
   if (c->failed)
      return true;
   if (v.b) {
      unsup(c, "%s of a boolean", nir_op_infos[alu->op].name);
      return true;
   }
   unsigned dsub = db < 32 ? db : 0;
   if (db <= sb) {                      /* truncation / identity: the low bits are the value */
      v.sub = dsub ? dsub : v.sub;
      if (db < sb)
         v.zx = 0;
      if (db == 32)
         v.sub = 0;
      if (v.k == VK_CONST && dsub)
         v.v &= (1u << dsub) - 1;
      *valp(c, &alu->def, 0) = v;
      return true;
   }
   /* extension: sb is 8 or 16, db is 16 or 32 */
   uint32_t mask = (1u << sb) - 1;
   if (v.k == VK_CONST) {
      uint32_t x = v.v & mask;
      if (sgn && (x >> (sb - 1)))
         x |= ~mask;
      if (dsub)
         x &= (1u << dsub) - 1;
      *valp(c, &alu->def, 0) = (struct val){.k = VK_CONST, .v = x};
      return true;
   }
   if (!sgn && v.zx && v.sub == sb && !dsub) {        /* already zero-extended by the load */
      v.sub = 0;
      v.zx = 0;
      *valp(c, &alu->def, 0) = v;
      return true;
   }
   unsigned r, d = agx3_new_vreg(c->f);
   gather(c, &v, 1, &r);
   if (!sgn) {
      unsigned k = mat_const(c, mask);
      EMIT(c, 443, OP_D(d), OP_I(0), OP_S(r), OP_I(0), OP_S(k), OP_I(0));
   } else if (sb == 16) {
      EMIT(c, 11084, OP_D(d), OP_I(0), OP_SL(r), OP_I(0x8), OP_I(0));
   } else {
      unsigned t = agx3_new_vreg(c->f);
      EMIT(c, 15311, OP_D(t), OP_I(0), OP_I(0), OP_S(r), OP_I(0), OP_I(24), OP_I(0x20));
      EMIT(c, 16957, OP_D(d), OP_I(0), OP_S(t), OP_I(0x8), OP_I(24));
   }
   *valp(c, &alu->def, 0) = (struct val){.k = VK_REG, .v = d, .sub = dsub};
   return true;
}

/* packing of two 16-bit halves (nir_opt_algebraic writes it for `a16 | b16 << 16` shapes): lo = a & 0xffff, hi = b << 16, or */
static bool isel_pack16(struct ctx *c, nir_alu_instr *alu)
{
   if (alu->op == nir_op_pack_32_2x16_split) {
      struct val a = srcval(c, alu, 0), b = srcval(c, alu, 1);
      if (c->failed)
         return true;
      if (a.b || b.b) {
         unsup(c, "pack_32_2x16_split of a boolean");
         return true;
      }
      if (a.k == VK_CONST && b.k == VK_CONST) {
         *valp(c, &alu->def, 0) = (struct val){.k = VK_CONST, .v = (a.v & 0xffff) | (b.v << 16)};
         return true;
      }
      struct val t[2] = {a, b};
      unsigned r[2], k16 = 0, lo, hi, d = agx3_new_vreg(c->f);
      gather(c, t, 2, r);
      k16 = mat_const(c, 0xffff);
      lo = agx3_new_vreg(c->f);
      EMIT(c, 443, OP_D(lo), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(k16), OP_I(0));
      unsigned amt = mat_const(c, 16);
      hi = agx3_new_vreg(c->f);
      EMIT(c, 15312, OP_D(hi), OP_I(0), OP_I(0), OP_S(r[1]), OP_I(0), OP_S(amt), OP_I(0), OP_I(0x20));
      EMIT(c, 14496, OP_D(d), OP_I(0), OP_S(lo), OP_I(0), OP_S(hi), OP_I(0));
      *valp(c, &alu->def, 0) = (struct val){.k = VK_REG, .v = d};
      return true;
   }
   if (alu->op == nir_op_unpack_32_2x16_split_x || alu->op == nir_op_unpack_32_2x16_split_y) {
      struct val a = srcval(c, alu, 0);
      if (c->failed)
         return true;
      if (a.b) {
         unsup(c, "unpack_32_2x16_split of a boolean");
         return true;
      }
      bool y = alu->op == nir_op_unpack_32_2x16_split_y;
      if (a.k == VK_CONST) {
         *valp(c, &alu->def, 0) = (struct val){.k = VK_CONST, .v = y ? a.v >> 16 : a.v & 0xffff};
         return true;
      }
      if (!y) {                    /* the low half is the value: a sub-word descriptor of the same register */
         a.sub = 16;
         *valp(c, &alu->def, 0) = a;
         return true;
      }
      unsigned r, amt, d = agx3_new_vreg(c->f);
      gather(c, &a, 1, &r);
      amt = mat_const(c, 16);
      EMIT(c, 17166, OP_D(d), OP_I(0), OP_I(0), OP_S(r), OP_I(0), OP_S(amt), OP_I(0), OP_I(0x20));
      *valp(c, &alu->def, 0) = (struct val){.k = VK_REG, .v = d, .sub = 16};
      return true;
   }
   return false;
}


/* f32 <-> f16 halves (pack_half_2x16 / unpack_half_2x16 and the split forms: HLSL f32tof16 / f16tof32). Apple's compute code converts with op1038 `fconv_dd R<d>L|H, #0x20, R<s>, #m, #0x80`
 * (f32 -> f16 into one half) and op1026 `fconv_dd R<d>, #0x20, R<s>L|H, #m, #0x80` (f16 half -> f32): oracle corpus O (ToneMapCS, CopyBackPostBufferCS ...), 228 / 228 gpudb rows byte-exact
 * (capg/tests/capg_rows_fconv.tsv). A constant f32 half is folded; the high half of a pack with the constant 0.0 is op575 `R<d>H, #0` (the ldimm of the f32 compare). */
static struct val srcval_comp(struct ctx *c, nir_alu_instr *alu, unsigned i, unsigned k)
{
   struct val v = *valp(c, alu->src[i].src.ssa, alu->src[i].swizzle[k]);
   if (v.k == VK_UNDEF || v.k == VK_NONE)
      unsup(c, "an undefined value is a source of %s", nir_op_infos[alu->op].name);
   return v;
}

static bool isel_half(struct ctx *c, nir_alu_instr *alu)
{
   bool pack = alu->op == nir_op_pack_half_2x16 || alu->op == nir_op_pack_half_2x16_split;
   bool unpack = alu->op == nir_op_unpack_half_2x16;
   if (!pack && !unpack)
      return false;
   if (pack) {
      struct val h[2];
      if (alu->op == nir_op_pack_half_2x16) {
         h[0] = srcval_comp(c, alu, 0, 0);
         h[1] = srcval_comp(c, alu, 0, 1);
      } else {
         h[0] = srcval_comp(c, alu, 0, 0);
         h[1] = srcval_comp(c, alu, 1, 0);
      }
      if (c->failed)
         return true;
      if (h[0].b || h[1].b) {
         unsup(c, "%s of a boolean", nir_op_infos[alu->op].name);
         return true;
      }
      if (h[0].k == VK_CONST && h[1].k == VK_CONST) {
         float a, b;
         memcpy(&a, &h[0].v, 4);
         memcpy(&b, &h[1].v, 4);
         *valp(c, &alu->def, 0) = (struct val){.k = VK_CONST, .v = (uint32_t)_mesa_float_to_half(a) | (uint32_t)_mesa_float_to_half(b) << 16};
         return true;
      }
      /* both sources are gathered first: the two half writes of d must be adjacent (the allocator does not keep a half-written value alive across other definitions) */
      unsigned r[2] = {0, 0};
      bool z[2];
      for (unsigned q = 0; q < 2; q++) {
         z[q] = h[q].k == VK_CONST && h[q].v == 0;          /* +0.0 -> half 0 */
         if (!z[q])
            gather(c, &h[q], 1, &r[q]);
      }
      unsigned d = agx3_new_vreg(c->f);
      for (unsigned q = 0; q < 2; q++) {
         if (z[q])
            EMIT(c, 575, q ? OP_DH(d) : OP_DL(d), OP_I(0));
         else
            EMIT(c, 1038, q ? OP_DH(d) : OP_DL(d), OP_I(0), OP_S(r[q]), OP_I(0), OP_I(0x80));
      }
      *valp(c, &alu->def, 0) = (struct val){.k = VK_REG, .v = d};
      return true;
   }
   struct val a = srcval(c, alu, 0);
   if (c->failed)
      return true;
   if (a.b || (a.k == VK_REG && a.sub && a.sub != 16)) {
      unsup(c, "%s of a boolean or of a %u-bit value", nir_op_infos[alu->op].name, a.sub);
      return true;
   }
   unsigned n = 2;
   nir_component_mask_t used = nir_def_components_read(&alu->def);
   for (unsigned k = 0; k < n; k++) {
      if (!(used & (1u << k)))
         continue;
      bool hi = k == 1;
      if (a.k == VK_CONST || (hi && a.k == VK_REG && a.sub == 16)) {
         uint32_t bits = a.k == VK_CONST ? (hi ? a.v >> 16 : a.v & 0xffff) : 0;
         float f = _mesa_half_to_float((uint16_t)bits);
         uint32_t u;
         memcpy(&u, &f, 4);
         *valp(c, &alu->def, k) = (struct val){.k = VK_CONST, .v = u};
         continue;
      }
      unsigned r, d = agx3_new_vreg(c->f);
      gather(c, &a, 1, &r);
      EMIT(c, 1026, OP_D(d), OP_I(0), hi ? OP_SH(r) : OP_SL(r), OP_I(0), OP_I(0x80));
      *valp(c, &alu->def, k) = (struct val){.k = VK_REG, .v = d};
   }
   return true;
}

/* ---- s2a: float compares in a fragment program ----
 * The only float-compare forms with render hardware precedent are the selects of fmin / fmax: `op10605 d, #0, #cc, a, #m, b, #m, x, #m, y, #m` = `d = (a cc b) ? x : y` with cc 3 for
 * min (a < b: x = a, y = b) and cc 7 for max (a > b), run by the s1 set 365 (float10: fmin, fmax). `flt32(a, b)` becomes cc 3 on (a, b) when a was defined before b (the source said
 * `a < b`) and cc 7 on (b, a) when a was defined after b (glslang turns `b > a` into flt32(a, b) with the operands swapped; the mirrored form is the same compare). Strictness at equality
 * is NOT known (E23.4): the products keep a == b off the required pixels. ==, !=, <=, >= are refused (no code known: E23.4). A compare is fused into the b32csel that selects with it
 * (the select form above); any other use (an `if`, a boolean) gets the same instruction with the register constants 1 and 0 as results. */
static void frag_fcmp(struct ctx *c, nir_alu_instr *alu, struct val *s)
{
   if (alu->op != nir_op_flt32) {
      unsup(c, "float compare %s (== != <= >= have no instruction form with render hardware precedent: only the selects of fmin / fmax, cc 3 and cc 7, ran; the codes of the others are unknown, E23.4)",
            nir_op_infos[alu->op].name);
      return;
   }
   bool gt = alu->src[0].src.ssa->index > alu->src[1].src.ssa->index;
   if (gt) {
      struct val t = s[0];
      s[0] = s[1];
      s[1] = t;
   }
   unsigned r[2];
   gather(c, s, 2, r);
   if (c->failed)
      return;
   bool fuse = list_is_empty(&alu->def.uses) ? false : true;
   nir_foreach_use(u, &alu->def) {
      nir_instr *p = nir_src_use_instr(u);
      if (p->type != nir_instr_type_alu || nir_instr_as_alu(p)->op != nir_op_b32csel || u != &nir_instr_as_alu(p)->src[0].src)
         fuse = false;
   }
   nir_foreach_if_use(u, &alu->def)
      fuse = false;
   if (fuse && c->nfcmp < ARRAY_LEN(c->fcmp)) {
      c->fcmp[c->nfcmp].a = r[0];
      c->fcmp[c->nfcmp].b = r[1];
      c->fcmp[c->nfcmp].cc = gt ? 2 : 1;      /* FPSEM: Apple's ordered cc 1 / 2 (oracle sel1: op10605 cc 1 lt, 2 gt, 5 ge, 0 eq; a NaN takes the false arm) */
      *valp(c, &alu->def, 0) = (struct val){.k = VK_FCMP, .v = c->nfcmp++};
      return;
   }
   unsigned one = mat_const(c, 1), zero = mat_const(c, 0), d = agx3_new_vreg(c->f);
   EMIT(c, 10605, OP_D(d), OP_I(0), OP_I(gt ? 2 : 1), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0), OP_S(one), OP_I(0), OP_S(zero), OP_I(0));
   set_reg(c, alu, d, true);
}

static void frag_fsel(struct ctx *c, nir_alu_instr *alu, struct val *s)
{
   struct val arms[2] = {s[1], s[2]};
   unsigned r[2];
   gather(c, arms, 2, r);
   if (c->failed)
      return;
   unsigned d = agx3_new_vreg(c->f);
   EMIT(c, 10605, OP_D(d), OP_I(0), OP_I(c->fcmp[s[0].v].cc), OP_S(c->fcmp[s[0].v].a), OP_I(0), OP_S(c->fcmp[s[0].v].b), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0));
   set_reg(c, alu, d, false);
}

static void isel_alu(struct ctx *c, nir_alu_instr *alu)
{
   const nir_op_info *info = &nir_op_infos[alu->op];
   unsigned ns = info->num_inputs;
   struct val s[3];
   unsigned r[3];
   if (isel_convert(c, alu) || isel_pack16(c, alu) || isel_half(c, alu))
      return;
   if (alu->op == nir_op_mov && alu->def.num_components == 1) {         /* any bit size: a copy of the descriptor */
      struct val mv = srcval(c, alu, 0);
      if (!c->failed)
         *valp(c, &alu->def, 0) = mv;
      return;
   }
   if (alu->op == nir_op_vec2 || alu->op == nir_op_vec3 || alu->op == nir_op_vec4) {
      /* a vector value is only a list of scalar descriptors: a store (or a later swizzle) picks them up; a tuple is built there */
      for (unsigned k = 0; k < ns; k++) {
         if (c->ps_img && valp(c, alu->src[k].src.ssa, alu->src[k].swizzle[0])->k == VK_UNDEF) {
            *valp(c, &alu->def, k) = (struct val){.k = VK_UNDEF};      /* CAPIMPL5: the unused z / w of an image coordinate (dxil-spirv pads it); a consumer that reads it refuses */
            continue;
         }
         struct val sv = srcval(c, alu, k);
         if (c->failed)
            return;
         *valp(c, &alu->def, k) = sv;
      }
      return;
   }
   if (alu->def.bit_size == 64 && alu->def.num_components == 1 && (alu->op == nir_op_pack_64_2x32_split || alu->op == nir_op_pack_64_2x32 || alu->op == nir_op_iadd || alu->op == nir_op_ishl || alu->op == nir_op_imul ||
        alu->op == nir_op_u2u64 || alu->op == nir_op_i2i64))
      return;      /* GG6F: 64-bit pointer arithmetic has no value of its own: global_addr reads the tree at the load / store; any other use finds no value and is refused there */
   if (alu->def.num_components != 1 || alu->def.bit_size != 32) {
      unsup(c, "ALU %s with %u components of %u bits", info->name, alu->def.num_components, alu->def.bit_size);
      return;
   }
   if (c->skip[alu->def.index] == 1 || c->skip[alu->def.index] == 2 || c->skip[alu->def.index] == 3)
      return; /* folded into its users */
   for (unsigned k = 0; k < ns; k++) {
      if (alu->src[k].src.ssa->bit_size != 32 &&
          !(c->frag && alu->op == nir_op_u2f32 && nir_def_instr(alu->src[k].src.ssa)->type == nir_instr_type_intrinsic &&
            nir_instr_as_intrinsic(nir_def_instr(alu->src[k].src.ssa))->intrinsic == nir_intrinsic_load_pixel_coord)) {
         unsup(c, "%s with a %u-bit source", info->name, alu->src[k].src.ssa->bit_size);
         return;
      }
      nir_def *sd = alu->src[k].src.ssa;
      /* operands folded into this instruction have no value of their own */
      if ((alu->op == nir_op_fadd && (int)k == fneg_choice(alu)) ||
          (alu->op == nir_op_iadd && c->skip[sd->index] == 2)) {
         s[k] = (struct val){.k = VK_NONE, .b = false, .v = 0};
         continue;
      }
      s[k] = srcval(c, alu, k);
   }
   if (c->failed)
      return;

   if (c->frag)
      for (unsigned k = 0; k < ns; k++)
         if ((s[k].k == VK_FF && !(alu->op == nir_op_b32csel && k == 0)) || s[k].k == VK_FFSEL) {
            unsup(c, "a front-facing value used as data (%s): only `gl_FrontFacing ? const : const` per colour component has a capture", info->name);
            return;
         }
   if (c->frag && alu->op == nir_op_flt32) {
      frag_fcmp(c, alu, s);
      return;
   }
   if (c->frag && alu->op == nir_op_b32csel && s[0].k == VK_FCMP) {
      frag_fsel(c, alu, s);
      return;
   }
   if (alu->op == nir_op_flt32 || alu->op == nir_op_fge32 || alu->op == nir_op_feq32 || alu->op == nir_op_fneu32) {
      /* compute / vertex float compare (capture c_f32_cmp, hardware-checked table): op10692 into a half, the high half zeroed by op575; != is cc 0 with the results swapped.
       * Pixel shaders take it for >= == != (Apple's pixel programs use op10692 too: oracle corpus O); < keeps the fused op10605 select of the hardware-passed fmin / fmax set */
      gather(c, s, 2, r);
      unsigned cc = alu->op == nir_op_flt32 ? 1 : alu->op == nir_op_fge32 ? 5 : 0, d = agx3_new_vreg(c->f);
      bool ne = alu->op == nir_op_fneu32;
      EMIT(c, 10692, OP_DL(d), OP_I(0), OP_I(cc), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0), OP_I(ne ? 0 : 1), OP_I(ne ? 1 : 0));
      EMIT(c, 575, OP_DH(d), OP_I(0));
      set_reg(c, alu, d, true);
      return;
   }
   /* compares */
   for (unsigned q = 0; q < ARRAY_LEN(cmps); q++) {
      if (alu->op != cmps[q].op)
         continue;
      gather(c, s, 2, r);
      unsigned d = agx3_new_vreg(c->f);
      bool swap = cmps[q].swap && agx3_opts.precedent_off;      /* every passed kernel has the result immediates #1, #0 (op12297 in icmp_*, p8..pf): without --precedent=off the sense is negated elsewhere */
      EMIT(c, 12297, OP_D(d), OP_I(0), OP_I(cmps[q].cc), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0),
           OP_I(swap ? 0 : 1), OP_I(swap ? 1 : 0));
      set_reg(c, alu, d, true);
      if (cmps[q].swap && !agx3_opts.precedent_off) {
         if (neg_aware_uses(&alu->def))
            valp(c, &alu->def, 0)->neg = 1;
         else {
            unsigned one = mat_const(c, 1), d2 = agx3_new_vreg(c->f);
            EMIT(c, 17880, OP_D(d2), OP_I(0), OP_S(d), OP_I(0), OP_S(one), OP_I(0));
            set_reg(c, alu, d2, true);
         }
      }
      return;
   }

   switch (alu->op) {
   case nir_op_mov:
      *valp(c, &alu->def, 0) = s[0];
      return;
   case nir_op_fcanonicalize:
      /* D3D11-PATH D.27: nir_opt_algebraic writes fcanonicalize under a flush-to-zero float mode (fneg(fneg a), a value used as an integer). A move: Apple's G17X compiler folds the same
       * canonicalizing form `as_type<uint>(x + -0.0f)` to a plain copy even without fast math (oracle 2026-11-25, k_canon: lddev + stdev, no ALU), so Apple does not flush there either */
      *valp(c, &alu->def, 0) = s[0];
      return;
   case nir_op_b2i32:
      if (!s[0].b) {
         unsup(c, "b2i32 of a value that is not a hardware boolean");
         return;
      }
      *valp(c, &alu->def, 0) = (struct val){.k = VK_REG, .b = false, .v = s[0].v};
      return;
   case nir_op_ineg:
      if (s[0].b) { /* NIR: ineg(true = ~0) = 1, hardware true is already 1 */
         *valp(c, &alu->def, 0) = (struct val){.k = VK_REG, .b = false, .v = s[0].v};
         return;
      }
      break;
   case nir_op_inot:
      if (s[0].b) { /* NIR: ~true = false for ~0; hardware true is 1: xor 1 */
         gather(c, s, 1, r);
         unsigned k = mat_const(c, 1), d = agx3_new_vreg(c->f);
         EMIT(c, 17880, OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(k), OP_I(0));
         set_reg(c, alu, d, true);
         return;
      }
      break;
   case nir_op_iadd:
      /* a NIR boolean is 0 / ~0 (= -1) as an integer, the hardware one 0 / 1: x + b = x - hw(b) (isub, op12592). nir_opt_algebraic writes it for `x - (uint)cond` (FXAA) */
      if (s[0].b != s[1].b) {
         unsigned q = s[0].b ? 0 : 1;
         if (s[q].neg || s[1 - q].k == VK_NONE) {
            unsup(c, "iadd of a negated boolean or of a boolean and a folded product");
            return;
         }
         struct val t[2] = {s[1 - q], s[q]};
         gather(c, t, 2, r);
         unsigned d = agx3_new_vreg(c->f);
         EMIT(c, 12592, OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0));
         set_reg(c, alu, d, false);
         return;
      }
      break;
   case nir_op_iand:
   case nir_op_ior:
   case nir_op_ixor:
      if (s[0].b != s[1].b) {
         /* OITCHAIN part B (OITB, dxilconv's CreatePrefixSum_Pass1_CS / SortAndRenderCS: a comparison or-ed / and-ed with an integer): the NIR boolean is 0 / ~0 as an integer, the hardware one 0 / 1: the boolean
          * operand becomes 0 - hw(b) (isub, as iadd above) and the operation is the plain integer one */
         const unsigned q = s[0].b ? 0 : 1;

         if (!(agx3_opts.gg_mask & AGX3_GG_OITCHAIN) || s[q].neg || s[1 - q].k == VK_NONE || s[q].k == VK_NONE) {
            unsup(c, "%s of a boolean and an integer", info->name);
            return;
         }
         gather(c, &s[q], 1, &r[q]);
         unsigned z = mat_const(c, 0), d = agx3_new_vreg(c->f);
         if (c->failed)
            return;
         EMIT(c, 12592, OP_D(d), OP_I(0), OP_S(z), OP_I(0), OP_S(r[q]), OP_I(0));
         s[q] = (struct val){.k = VK_REG, .b = false, .v = d};
      }
      break;
   case nir_op_b32csel: {
      if (c->frag && s[0].k == VK_FF) {
         if (s[1].k == VK_CONST && s[2].k == VK_CONST) {
            int ca = agx3_imm_code(s[1].v), cb = agx3_imm_code(s[2].v);
            if (s[1].v == s[2].v)
               *valp(c, &alu->def, 0) = (struct val){.k = VK_CONST, .v = s[1].v};
            else if (ca >= 0 && cb >= 0 && (((s[1].v == 0 || s[1].v == 0x3f800000u) && (s[2].v == 0 || s[2].v == 0x3f800000u))))   /* GG4SPEC C.1: the captured fast form is the float 0 / 1.0 colour pair only */
               *valp(c, &alu->def, 0) = (struct val){.k = VK_FFSEL, .v = (unsigned)ca << 8 | (unsigned)cb};
            else
               goto ff_general;
            return;
         }
ff_general:
         /* GG4SPEC C.1 general form (oracle ff_fs): op14981 T.L = SR_BACKFACE; op12320 d = (T.L == 0) ? a : b (BACKFACE = 0 for a front face) */
         unsigned T = agx3_new_vreg(c->f), d = agx3_new_vreg(c->f), ra, rb;
         if (s[1].b != s[2].b) { unsup(c, "gl_FrontFacing ? a : b selecting between a boolean and an integer"); return; }
         gather(c, &s[1], 1, &ra);
         gather(c, &s[2], 1, &rb);
         if (c->failed) return;
         EMIT(c, 14981, OP_DL(T), OP_I(0), OP_SR(SR_BACKFACE), OP_I(0));
         EMIT(c, 12320, OP_D(d), OP_I(0), OP_I(0xc), OP_SL(T), OP_I(0), OP_I(0), OP_S(ra), OP_I(0), OP_S(rb), OP_I(0));
         set_reg(c, alu, d, s[1].b);
         return;
         unsup(c, "gl_FrontFacing ? a : b with a non-constant arm (only the captured shape: two constant codes per component)");
         return;
      }
      bool selb = s[1].b || s[2].b;
      if (selb) {
         /* S5: selecting booleans: the hardware's true is 1, NIR's constant true is ~0u, so a constant arm is converted (0 -> 0, ~0u -> 1);
          * anything else (an integer, another constant) is not a boolean and stays refused */
         for (unsigned q = 1; q <= 2; q++) {
            if (s[q].b)
               continue;
            if (s[q].k == VK_CONST && (s[q].v == 0 || s[q].v == 0xffffffffu)) {
               s[q].v = s[q].v ? 1 : 0;
               s[q].b = true;
               continue;
            }
            unsup(c, "b32csel selecting between a boolean and a value that is not a boolean");
            return;
         }
      }
      gather(c, s, 3, r);
      unsigned d = agx3_new_vreg(c->f);
      /* (c == 0) ? y : x  (kernel `isel`: #0xc, immediate 0) */
      if (s[0].neg) {                       /* the condition register holds the negation: the arms swap */
         unsigned t = r[1];
         r[1] = r[2];
         r[2] = t;
      }
      EMIT(c, 12290, OP_D(d), OP_I(0), OP_I(0xc), OP_S(r[0]), OP_I(0), OP_I(0), OP_S(r[2]), OP_I(0),
           OP_S(r[1]), OP_I(0));
      set_reg(c, alu, d, selb);
      return;
   }
   default:
      break;
   }

   /* everything below reads integers / floats (and, or, xor of two booleans are fine: 0/1 values) */
   bool bool_logic = (alu->op == nir_op_iand || alu->op == nir_op_ior || alu->op == nir_op_ixor) &&
                     s[0].b && s[1].b;
   if (!bool_logic && !nobool(c, alu, s, ns))
      return;

   switch (alu->op) {
   case nir_op_iadd: {
      /* imad: iadd(imul(a, b), x) where the imul has no other user */
      for (unsigned q = 0; q < 2; q++) {
         nir_def *d = alu->src[q].src.ssa;
         if (c->skip[d->index] == 2) {
            nir_alu_instr *mul = nir_instr_as_alu(nir_def_instr(d));
            struct val t[3] = {srcval(c, mul, 0), srcval(c, mul, 1), s[1 - q]};
            if (c->failed || !nobool(c, mul, t, 2))
               return;
            gather(c, t, 3, r);
            unsigned dd = agx3_new_vreg(c->f);
            EMIT(c, 11757, OP_D(dd), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0), OP_S(r[2]), OP_I(0));
            set_reg(c, alu, dd, false);
            return;
         }
      }
      for (unsigned q = 0; q < 2; q++) {
         if (s[q].k == VK_CONST && s[q].v <= 255 && s[1 - q].k != VK_CONST) {
            gather(c, &s[1 - q], 1, r);
            unsigned d = agx3_new_vreg(c->f);
            EMIT(c, 11079, OP_D(d), OP_I(0), OP_I(s[q].v), OP_S(r[0]), OP_I(0));
            set_reg(c, alu, d, false);
            return;
         }
      }
      if (agx3_opts.args_uniform_src && s[0].k == VK_ARG && s[1].k == VK_ARG) {   /* S6: the form of ktabx kernel 224: both sources are uniform words */
         unsigned d = agx3_new_vreg(c->f);
         EMIT(c, 11082, OP_D(d), OP_I(0), arg_uniform(s[0].v), OP_I(0), arg_uniform(s[1].v), OP_I(0));
         c->f->args_usrc = true;
         set_reg(c, alu, d, false);
         return;
      }
      gather(c, s, 2, r);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, 11082, OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_isub: {
      gather(c, s, 2, r);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, 12592, OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_ineg: {
      unsigned z = mat_const(c, 0);
      gather(c, s, 1, r);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, 12592, OP_D(d), OP_I(0), OP_S(z), OP_I(0), OP_S(r[0]), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_imul: {
      if (agx3_opts.args_uniform_src && s[0].k == VK_ARG && s[1].k == VK_ARG) {
         unsigned d = agx3_new_vreg(c->f);
         EMIT(c, 11756, OP_D(d), OP_I(0), arg_uniform(s[0].v), OP_I(0), arg_uniform(s[1].v), OP_I(0), OP_I(0));
         c->f->args_usrc = true;
         set_reg(c, alu, d, false);
         return;
      }
      gather(c, s, 2, r);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, 11756, OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_umul_high:
   case nir_op_imul_high: {        /* section 14: op11724 R<q>_R<q+1> = a * b (64 bits), the result is the high word */
      unsigned m = alu->op == nir_op_imul_high ? 0x8 : 0;
      gather(c, s, 2, r);
      unsigned q = new_tuple(c, 2);
      EMIT(c, 11724, OP_DT(q, 2), OP_I(0), OP_S(r[0]), OP_I(m), OP_S(r[1]), OP_I(m), OP_I(0));
      unsigned h = agx3_new_vreg(c->f);    /* the high word once into a plain register (gather would copy it at every use) */
      EMIT(c, 11079, OP_D(h), OP_I(0), OP_I(0), OP_SO(q, 1), OP_I(0));
      set_reg(c, alu, h, false);
      return;
   }
   case nir_op_iand:
   case nir_op_ior:
   case nir_op_ixor: {
      unsigned id = alu->op == nir_op_iand ? 443 : alu->op == nir_op_ior ? 14496 : 17880;
      gather(c, s, 2, r);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, id, OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0));
      set_reg(c, alu, d, s[0].b);
      return;
   }
   case nir_op_inot: {
      gather(c, s, 1, r);
      unsigned k = mat_const(c, 0xffffffffu), d = agx3_new_vreg(c->f);
      EMIT(c, 17880, OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(k), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_ishl:
   case nir_op_ushr: {
      unsigned id = alu->op == nir_op_ishl ? 15312 : 17166;
      gather(c, s, 1, r);
      unsigned amt = amount31(c, s[1]), d = agx3_new_vreg(c->f);
      EMIT(c, id, OP_D(d), OP_I(0), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(amt), OP_I(0), OP_I(0x20));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_ishr: {
      gather(c, s, 1, r);
      unsigned amt = amount31(c, s[1]), d = agx3_new_vreg(c->f);
      EMIT(c, 16959, OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0x8), OP_SL(amt), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_fadd: {
      int folded = fneg_choice(alu);
      struct val t[2] = {s[0], s[1]};
      uint64_t negmod = 0;
      if (folded >= 0) {
         nir_alu_instr *neg = nir_instr_as_alu(nir_def_instr(alu->src[folded].src.ssa));
         struct val inner = srcval(c, neg, 0);
         if (c->failed || !nobool(c, neg, &inner, 1))
            return;
         t[0] = s[1 - folded];
         t[1] = inner;
         negmod = 0x2; /* source modifier bit 1: negate (kernel `fsub`) */
      }
      if (c->frag && folded < 0) {            /* fs_pos: float(x) + 0.5 = op1028 with the immediate code of 0.5 (capture code/b350b6bfe17f3b02) */
         for (unsigned q = 0; q < 2; q++) {
            int code = t[q].k == VK_CONST ? agx3_imm_code(t[q].v) : -1;
            if (code >= 0 && t[1 - q].k != VK_CONST && !t[1 - q].b) {
               gather(c, &t[1 - q], 1, r);
               unsigned d = agx3_new_vreg(c->f);
               EMIT(c, 1028, OP_D(d), OP_I(0), OP_I(code), OP_S(r[0]), OP_I(0));
               set_reg(c, alu, d, false);
               return;
            }
         }
      }
      gather(c, t, 2, r);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, 1020, OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(negmod));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_fmul: {
      if (c->frag) {                          /* fs_pos: x / 64 = op3320 #1 (capture code/b350b6bfe17f3b02; no other power of two has a capture) */
         for (unsigned q = 0; q < 2; q++)
            if (s[q].k == VK_CONST && s[q].v == 0x3c800000u && s[1 - q].k != VK_CONST && !s[1 - q].b) {
               gather(c, &s[1 - q], 1, r);
               unsigned d = agx3_new_vreg(c->f);
               EMIT(c, 3320, OP_D(d), OP_I(0), OP_I(1), OP_S(r[0]), OP_I(0));
               set_reg(c, alu, d, false);
               return;
            }
      }
      gather(c, s, 2, r);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, 3312, OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_ffma: {
      gather(c, s, 3, r);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, 2212, OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0), OP_S(r[2]), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_fmin:
   case nir_op_fmax: {
      gather(c, s, 2, r);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, 10605, OP_D(d), OP_I(0), OP_I(alu->op == nir_op_fmax ? 7 : 3), OP_S(r[0]), OP_I(0),
           OP_S(r[1]), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(r[1]), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_frcp:
   case nir_op_frsq:
   case nir_op_fexp2:
   case nir_op_flog2: {
      /* the approximate transcendentals (hardware-proven, gpudb ops 3680 / 3872 / 1294 / 2592; fdiv, fpow, exp, log, normalize arrive here through the NIR lowerings) */
      static const unsigned id_of[] = { [nir_op_frcp] = 3680, [nir_op_frsq] = 3872, [nir_op_fexp2] = 1294, [nir_op_flog2] = 2592 };
      gather(c, s, 1, r);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, id_of[alu->op], OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_fsin:
   case nir_op_fcos: {
      /* INTEGRATION 016.1: Apple's fast-math sin / cos (oracle ./scratch/agx-c17-build/gb/sc_cs__main, c_f32_math1 of capture 2026-11-19; rows capg_rows_trig.tsv).
       *   q = fma(x, 2/pi, 1.5 * 2^23)            the low mantissa bits of q are the quadrant k = rint(x * 2/pi)
       *   r = x * 2/pi - k                         three-part Cody-Waite: fma(x, hi, -k), fma(x, mid, r), fma(x, lo, r)
       *   o = 1 - |r|                              op1028 #0x30 (1.0) with abs + negate
       *   sin: t = (k & 1) ? o : r     cos: t = (k & 1) ? -r : o      s = (k & 2) ? -t : t    (op12290 cc 0xf = bit test, mod 0x2 = negate)
       *   y = op3968(s) * s                        op3968 = sin(pi/2 s) / s on [-1, 1] (the hardware primitive; fitted: 112 / 128 M5 results bit-exact, the rest within 2 ulp)
       *   |x| < 2^-12: y = x (sin) / 1 (cos); |x| > 2^22 pi/2 (k no longer fits the magic window): y = 0.
       * Apple keeps the six constants in uniforms (the metallib's constant program, U4/2 .. U9/4) and does the two fix-ups with op10615 / op10616 / op10606; we have no
       * uniform constant pool, so the constants are ldimm registers and the fix-ups are fsel op10605 (cc 1 <, cc 5 >=, cc 6 <=): NaN and inf give 0 as Apple's op10606 cc 6 select. */
      bool cosine = alu->op == nir_op_fcos;
      gather(c, s, 1, r);
      unsigned x = r[0];
      unsigned hi = mat_const(c, 0x3f22f983u), mg = mat_const(c, 0x4b400000u);
      unsigned q = agx3_new_vreg(c->f), kn = agx3_new_vreg(c->f);
      EMIT(c, 2212, OP_D(q), OP_I(0), OP_S(x), OP_I(0), OP_S(hi), OP_I(0), OP_S(mg), OP_I(0));
      EMIT(c, 1020, OP_D(kn), OP_I(0), OP_S(mg), OP_I(0), OP_S(q), OP_I(0x2));
      unsigned mid = mat_const(c, 0x32dc9c88u), lo = mat_const(c, 0x25a94fe1u);
      unsigned r1 = agx3_new_vreg(c->f), r2 = agx3_new_vreg(c->f), r3 = agx3_new_vreg(c->f);
      EMIT(c, 2212, OP_D(r1), OP_I(0), OP_S(x), OP_I(0), OP_S(hi), OP_I(0), OP_S(kn), OP_I(0));
      EMIT(c, 2212, OP_D(r2), OP_I(0), OP_S(x), OP_I(0), OP_S(mid), OP_I(0), OP_S(r1), OP_I(0));
      EMIT(c, 2212, OP_D(r3), OP_I(0), OP_S(x), OP_I(0), OP_S(lo), OP_I(0), OP_S(r2), OP_I(0));
      unsigned o = agx3_new_vreg(c->f), t = agx3_new_vreg(c->f), sv = agx3_new_vreg(c->f);
      EMIT(c, 1028, OP_D(o), OP_I(0), OP_I(0x30), OP_S(r3), OP_I(0x6));
      if (cosine)
         EMIT(c, 12290, OP_D(t), OP_I(0), OP_I(0xf), OP_S(q), OP_I(0), OP_I(1), OP_S(r3), OP_I(0x2), OP_S(o), OP_I(0));
      else
         EMIT(c, 12290, OP_D(t), OP_I(0), OP_I(0xf), OP_S(q), OP_I(0), OP_I(1), OP_S(o), OP_I(0), OP_S(r3), OP_I(0));
      EMIT(c, 12290, OP_D(sv), OP_I(0), OP_I(0xf), OP_S(q), OP_I(0), OP_I(2), OP_S(t), OP_I(0x2), OP_S(t), OP_I(0));
      unsigned p = agx3_new_vreg(c->f), y = agx3_new_vreg(c->f);
      EMIT(c, 3968, OP_D(p), OP_I(0), OP_S(sv), OP_I(0));
      EMIT(c, 3312, OP_D(y), OP_I(0), OP_S(p), OP_I(0), OP_S(sv), OP_I(0));
      unsigned tiny = mat_const(c, 0x39800000u), y1 = agx3_new_vreg(c->f);
      if (cosine)          /* (|x| < 2^-12) ? 1 : y: a NaN compares false and keeps y */
         EMIT(c, 10605, OP_D(y1), OP_I(0), OP_I(1), OP_S(x), OP_I(0x4), OP_S(tiny), OP_I(0), OP_S(mat_const(c, 0x3f800000u)), OP_I(0), OP_S(y), OP_I(0));
      else                 /* (|x| >= 2^-12) ? y : x */
         EMIT(c, 10605, OP_D(y1), OP_I(0), OP_I(5), OP_S(x), OP_I(0x4), OP_S(tiny), OP_I(0), OP_S(y), OP_I(0), OP_S(x), OP_I(0));
      /* (|x| <= 2^22 pi/2) ? y : 0, Apple's op10606 cc 6: a large finite x, inf and NaN all give 0 (INTEGRATION 017c.8: Apple's behaviour, the coordinator's choice over D3D's NaN) */
      unsigned big = mat_const(c, 0x4ac90fdbu), z = mat_const(c, 0), d = agx3_new_vreg(c->f);
      {       /* FPSEM: D3D gives NaN for sin / cos of inf and NaN: x - x is 0 for a finite x (the old 0) and NaN for inf / NaN */
         z = agx3_new_vreg(c->f);
         EMIT(c, 1020, OP_D(z), OP_I(0), OP_S(x), OP_I(0), OP_S(x), OP_I(0x2));
      }
      EMIT(c, 10605, OP_D(d), OP_I(0), OP_I(6), OP_S(x), OP_I(0x4), OP_S(big), OP_I(0), OP_S(y1), OP_I(0), OP_S(z), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_ffloor:
   case nir_op_fceil:
   case nir_op_ftrunc:
   case nir_op_fround_even: {
      /* capture session G (E7): one instruction each, Apple's ids of g_k_round; fract is lowered to x - floor(x) (lower_ffract) */
      static const unsigned id_of[] = { [nir_op_ffloor] = 3808, [nir_op_fceil] = 3824, [nir_op_ftrunc] = 3840, [nir_op_fround_even] = 3792 };
      gather(c, s, 1, r);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, id_of[alu->op], OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_ufind_msb: {
      /* firstbithigh (oracle s11_oracle f1): Apple's spvFindUMSB code is op10891 t = msb(x), clz = 31 - t (with 32 for x == 0), msb = 31 - clz, then (x == 0) ? -1 : msb; that only
       * reproduces 31 - clz(x) if op10891 is the bit index of the highest set bit. Here: t = op10891(x), (x == 0) ? -1 : t (op12290, the b32csel form); 30 / 30 op10891 gpudb rows */
      gather(c, s, 1, r);
      unsigned t = agx3_new_vreg(c->f), m1 = mat_const(c, 0xffffffffu), d = agx3_new_vreg(c->f);
      EMIT(c, 10891, OP_D(t), OP_I(0), OP_S(r[0]), OP_I(0));
      EMIT(c, 12290, OP_D(d), OP_I(0), OP_I(0xc), OP_S(r[0]), OP_I(0), OP_I(0), OP_S(m1), OP_I(0), OP_S(t), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_fsqrt: {
      /* capture session G (E6): the fast-math kernel of g_k_sqrt computes sqrt(x) = op3312(op4000(x), x); the M5 reports sqrt(0) = 0, sqrt(-0) = -0, sqrt(inf) = inf,
       * sqrt(-x) = NaN, denormal input 0, at most 1 ulp over the normal range */
      gather(c, s, 1, r);
      unsigned t = agx3_new_vreg(c->f), d = agx3_new_vreg(c->f);
      EMIT(c, 4000, OP_D(t), OP_I(0), OP_S(r[0]), OP_I(0));
      EMIT(c, 3312, OP_D(d), OP_I(0), OP_S(t), OP_I(0), OP_S(r[0]), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_fneg:
   case nir_op_fabs: {
      gather(c, s, 1, r);
      unsigned k = mat_const(c, alu->op == nir_op_fneg ? 0x80000000u : 0x7fffffffu);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, alu->op == nir_op_fneg ? 17880 : 443, OP_D(d), OP_I(0), OP_S(r[0]), OP_I(0), OP_S(k), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_i2f32:
   case nir_op_u2f32: {
      gather(c, s, 1, r);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, 12104, OP_D(d), OP_I(0), OP_I(alu->op == nir_op_i2f32 ? 5 : 4), OP_I(0), OP_S(r[0]), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   case nir_op_f2i32:
   case nir_op_f2i32_sat:
   case nir_op_f2u32:
   case nir_op_f2u32_sat: {
      bool sgn = alu->op == nir_op_f2i32 || alu->op == nir_op_f2i32_sat;
      gather(c, s, 1, r);
      unsigned d = agx3_new_vreg(c->f);
      EMIT(c, 10225, OP_D(d), OP_I(0), OP_I(sgn ? 5 : 4), OP_I(1), OP_S(r[0]), OP_I(0));
      set_reg(c, alu, d, false);
      return;
   }
   default: {
      const char *why = "";
      switch (alu->op) {
      case nir_op_imin: case nir_op_imax: case nir_op_umin: case nir_op_umax:
         why = " (op12300 integer select: status RP, gpudb hw_proven=0, no kernel-table kernel)";
         break;
      default:
         break;
      }
      unsup(c, "nir op %s%s", info->name, why);
      return;
   }
   }
}

/* ===================================================================================
 * S2: structured control flow (design D3 / 4.2).
 *
 *  - `if` at a depth a hardware kernel shows: a flagged scope.
 *      then arm:   op11169 FLAG0 = (c >u 0)  ; op602 #0, FLAG0, #n   (lanes with c != 0 stay)   T   op597 #n
 *      else arm:   op11169 FLAG0 = (c == 0)  ; op602 #0, FLAG0, #n                              E   op597 #n
 *    (the design uses op603 for the then arm; op603 has hardware precedent only at nest 1, op602 at nests 1..3,
 *     so both arms use op602 with the flag compare chosen for the polarity). The else flag is recomputed: T may have
 *    written FLAG0 itself, and FLAG0 is never live across code.
 *  - `if` inside a loop, or deeper than the hardware shows: if-converted when both arms are pure ALU
 *    (all lanes execute both arms, each merge phi becomes an isel); otherwise refused with the open question.
 *  - loop: [header phi copies] op602 #0 FLAGTRUE #n ; Ltop: body ; [latch phi copies] op478 @Ltop ; op597 #n.
 *    A NIR `if (c) { break }` directly in the loop body is break_if(c) = op11169 FLAG0 = (c >u 0) ; op599 FLAG0 #n,
 *    and `if (c) {R} else {break}` is the mirror (c == 0). The rest of the body stays at loop level.
 *  - phis are copies (op11079 +0, the only move with hardware precedent: op606 is RP only, E9) in the masked arms /
 *    before the push / before the back edge, resolved as a parallel copy (a cycle goes through one scratch register).
 * =================================================================================== */
struct cfctx {
   unsigned depth;       /* flagged scopes open (the nest number of the next scope is depth + 1) */
   bool in_loop;         /* inside a loop scope at any depth */
   bool loop_level;      /* the list being emitted is directly the loop body (a break may be hoisted here) */
   bool force_flat;      /* inside an if-converted region: every nested if is converted too */
   unsigned brk;         /* section 18 (AGX3C_NEST_APPLE): the amount of a break issued here = 2 (the loop) + the if scopes open inside the innermost loop; 0 outside loops */
};

#define REFUSE_NEST "(the open-questions list E6: nest numbers and depth rules)"
#define REFUSE_E4 "(the open-questions list E4: does a break issued inside a nested if scope keep the broken lanes off after that scope's pop?)"
#define REFUSE_IFLOOP "(the open-questions list E6 nest rules, and E4 for the breaks it needs: no hardware-passed kernel has a push inside a loop scope)"

static void emit_list(struct ctx *c, struct exec_list *list, struct cfctx cx);
static void emit_block(struct ctx *c, nir_block *block);

static void emit_move(struct ctx *c, unsigned dst, struct val v)
{
   switch (v.k) {
   case VK_CONST:
      if (v.v == 0)
         EMIT(c, 574, OP_D(dst), OP_I(0));
      else
         EMIT(c, 12715, OP_D(dst), OP_I(0), OP_I(v.v));
      break;
   case VK_REG:
      EMIT(c, 11079, OP_D(dst), OP_I(0), OP_I(0), v.tup ? OP_SO(v.v, v.comp) : OP_S(v.v), OP_I(0));
      break;
   case VK_SR: {
      unsigned r = fresh_rld(c, v.v);
      EMIT(c, 11079, OP_D(dst), OP_I(0), OP_I(0), OP_S(r), OP_I(0));
      break;
   }
   case VK_ARG:
      EMIT(c, 606, OP_D(dst), OP_I(0), arg_uniform(v.v), OP_I(0));
      break;
   case VK_DP:
      EMIT(c, 606, OP_D(dst), OP_I(0), dp_uniform(v.v), OP_I(0));
      break;
   case VK_UNDEF:
      /* round 21a: a phi source that is undefined on its edge (Windows Terminal's AtlasEngine pixel shader: the default arm of its shading-type switch).  Any value is right there;
       * 0 keeps the register defined on every path (the colour-output check of an undefined component stays: frag_store) */
      EMIT(c, 574, OP_D(dst), OP_I(0));
      break;
   default:
      unsup(c, "internal: copy of a value without a descriptor");
   }
}

struct pcopy {
   unsigned dst;
   struct val src;
   bool done;
};

/* parallel copy: no move reads a destination another move has already written. A cycle (a swap: E9 says no swap
 * instruction is known) is broken with one scratch register: tmp = a; then every pending read of a reads tmp. */
static void emit_pcopy(struct ctx *c, struct pcopy *m, unsigned n)
{
   for (unsigned i = 0; i < n; i++)
      if (m[i].src.k == VK_REG && m[i].src.v == m[i].dst)
         m[i].done = true;
   for (;;) {
      bool any = false, prog = false;
      for (unsigned i = 0; i < n; i++) {
         if (m[i].done)
            continue;
         any = true;
         bool blocked = false;
         for (unsigned j = 0; j < n; j++)
            if (j != i && !m[j].done && m[j].src.k == VK_REG && m[j].src.v == m[i].dst)
               blocked = true;
         if (!blocked) {
            emit_move(c, m[i].dst, m[i].src);
            m[i].done = true;
            prog = true;
         }
      }
      if (!any)
         return;
      if (!prog) {
         unsigned i = 0;
         while (m[i].done)
            i++;
         unsigned tmp = agx3_new_vreg(c->f);
         EMIT(c, 11079, OP_D(tmp), OP_I(0), OP_I(0), OP_S(m[i].dst), OP_I(0));
         for (unsigned j = 0; j < n; j++)
            if (!m[j].done && m[j].src.k == VK_REG && m[j].src.v == m[i].dst)
               m[j].src.v = tmp;
      }
   }
}

static nir_phi_src *phi_src_of(nir_phi_instr *phi, nir_block *pred)
{
   nir_foreach_phi_src(ps, phi)
      if (ps->pred == pred)
         return ps;
   return NULL;
}

static unsigned phi_nsrc(nir_phi_instr *phi)
{
   unsigned n = 0;
   nir_foreach_phi_src(ps, phi)
      n++;
   return n;
}

static struct val phi_val(struct ctx *c, nir_phi_src *ps)
{
   struct val v = *valp(c, ps->src.ssa, 0);
   if (v.k == VK_NONE)
      unsup(c, "internal: phi source has no value");
   return v;
}

static bool phi_ok(struct ctx *c, nir_phi_instr *phi)
{
   if (phi->def.bit_size != 32 || phi->def.num_components != 1) {
      unsup(c, "phi of %u x %u bits", phi->def.num_components, phi->def.bit_size);
      return false;
   }
   return true;
}

static nir_block *next_block(nir_cf_node *n)
{
   nir_cf_node *nx = nir_cf_node_next(n);
   return nx && nx->type == nir_cf_node_block ? nir_cf_node_as_block(nx) : NULL;
}

static bool block_has_work(nir_block *b)
{
   nir_foreach_instr(i, b)
      if (i->type != nir_instr_type_phi)
         return true;
   return false;
}

static bool list_has_work(struct exec_list *l)
{
   foreach_list_typed(nir_cf_node, n, node, l) {
      if (n->type != nir_cf_node_block || block_has_work(nir_cf_node_as_block(n)))
         return true;
   }
   return false;
}

/* arms that may be executed speculatively by every lane: ALU, constants, undef, nested pure ifs, no memory, no jumps */
static bool pure_intrinsic(nir_instr *i)
{
   if (i->type != nir_instr_type_intrinsic)
      return false;
   switch (nir_instr_as_intrinsic(i)->intrinsic) {      /* S5: reading an id has no side effect */
   case nir_intrinsic_load_global_invocation_id:
   case nir_intrinsic_load_local_invocation_id:
   case nir_intrinsic_load_workgroup_id:
   case nir_intrinsic_load_workgroup_size:
   case nir_intrinsic_load_local_invocation_index:
      return true;
   default:
      return false;
   }
}

static bool list_pure(struct exec_list *l)
{
   foreach_list_typed(nir_cf_node, n, node, l) {
      if (n->type == nir_cf_node_block) {
         nir_foreach_instr(i, nir_cf_node_as_block(n))
            if (i->type != nir_instr_type_alu && i->type != nir_instr_type_load_const &&
                i->type != nir_instr_type_undef && i->type != nir_instr_type_phi && !pure_intrinsic(i))
               return false;
      } else if (n->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(n);
         if (!list_pure(&nif->then_list) || !list_pure(&nif->else_list))
            return false;
      } else
         return false;
   }
   return true;
}

static bool list_has_jump(struct exec_list *l)
{
   foreach_list_typed(nir_cf_node, n, node, l) {
      if (n->type == nir_cf_node_block) {
         nir_foreach_instr(i, nir_cf_node_as_block(n))
            if (i->type == nir_instr_type_jump)
               return true;
      } else if (n->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(n);
         if (list_has_jump(&nif->then_list) || list_has_jump(&nif->else_list))
            return true;
      }
      /* a loop's own breaks belong to that loop: not looked at here */
   }
   return false;
}

/* an arm that is nothing but (dead pure ALU and) a break: one block ending in `break` */
static bool arm_is_break(struct exec_list *l, bool *impure)
{
   *impure = false;
   if (exec_list_length(l) != 1)
      return false;
   nir_cf_node *n = exec_node_data(nir_cf_node, exec_list_get_head(l), node);
   if (n->type != nir_cf_node_block)
      return false;
   nir_block *b = nir_cf_node_as_block(n);
   if (!nir_block_ends_in_break(b))
      return false;
   nir_foreach_instr(i, b)
      if (i->type != nir_instr_type_alu && i->type != nir_instr_type_load_const && i->type != nir_instr_type_jump &&
          i->type != nir_instr_type_undef)
         *impure = true;
   return true;
}

static unsigned cond_reg(struct ctx *c, nir_if *nif)
{
   struct val cv = *valp(c, nif->condition.ssa, 0);
   unsigned r = 0;
   if (cv.k == VK_NONE) {
      unsup(c, "internal: if condition has no value");
      return 0;
   }
   if (cv.k == VK_SR) {
      unsup(c, "an if on a special register");
      return 0;
   }
   gather(c, &cv, 1, &r);
   return r;
}

/* FLAG0 = (c >u 0) (c != 0) when ne, else (c == 0): the compare shape of cf_if_st / cf_ret with the immediate 0 */
static void emit_flag(struct ctx *c, unsigned rc, bool ne)
{
   EMIT(c, 11169, OP_F(0), OP_I(0), OP_I(ne ? 0xa : 0xc), OP_S(rc), OP_I(0), OP_I(0));
}

static void emit_pop(struct ctx *c, unsigned n) { EMIT(c, 597, OP_I(AGX3_POP_WORD), OP_I(n)); }

#define AGX3_MAXPHI 256u   /* GG6T: phis at one merge (the tessellator kernels pass 64) */
static void emit_arm_copies(struct ctx *c, nir_phi_instr **phis, unsigned *dst, unsigned nph, nir_block *pred)
{
   struct pcopy m[AGX3_MAXPHI];
   unsigned n = 0;
   for (unsigned q = 0; q < nph && n < AGX3_MAXPHI; q++) {
      nir_phi_src *ps = phi_src_of(phis[q], pred);
      if (!ps) {
         unsup(c, "internal: if-merge phi without a source from the arm");
         return;
      }
      m[n++] = (struct pcopy){dst[q], phi_val(c, ps), false};
   }
   emit_pcopy(c, m, n);
}

static unsigned collect_phis(struct ctx *c, nir_block *merge, nir_phi_instr **phis)
{
   unsigned n = 0;
   if (!merge)
      return 0;
   nir_foreach_phi(phi, merge) {
      if (n >= AGX3_MAXPHI) {
         unsup(c, "more than %u phis at one merge", AGX3_MAXPHI);
         return n;
      }
      if (!phi_ok(c, phi))
         return n;
      phis[n++] = phi;
   }
   return n;
}

/* a flagged if scope (then arm; else arm only when it has work or phi copies) */
static void emit_if_scope(struct ctx *c, nir_if *nif, struct cfctx cx, bool need_else)
{
   nir_block *merge = next_block(&nif->cf_node);
   nir_phi_instr *phis[AGX3_MAXPHI];
   unsigned dst[AGX3_MAXPHI], nph = collect_phis(c, merge, phis);
   if (c->failed)
      return;
   for (unsigned q = 0; q < nph; q++) {
      dst[q] = agx3_new_vreg(c->f);
      *valp(c, &phis[q]->def, 0) = (struct val){.k = VK_REG, .b = false, .v = dst[q]};
      c->phi_done[phis[q]->def.index] = 1;
   }
   unsigned rc = cond_reg(c, nif);
   if (c->failed)
      return;
   unsigned n = cx.in_loop || agx3_opts.nest_apple ? 1 : cx.depth + 1;      /* inside a loop every if scope is `#1` (g_k_cfloop); the structural depth is cfctx.depth; section 18: always #1 */
   struct cfctx in = {cx.depth + 1, cx.in_loop, false, false, cx.brk ? cx.brk + 1 : 0};
   emit_flag(c, rc, !valp(c, nif->condition.ssa, 0)->neg);
   EMIT(c, 602, OP_I(0), OP_F(0), OP_I(n));
   emit_list(c, &nif->then_list, in);
   emit_arm_copies(c, phis, dst, nph, nir_if_last_then_block(nif));
   emit_pop(c, n);
   if (need_else) {
      emit_flag(c, rc, valp(c, nif->condition.ssa, 0)->neg);
      EMIT(c, 602, OP_I(0), OP_F(0), OP_I(n));
      emit_list(c, &nif->else_list, in);
      emit_arm_copies(c, phis, dst, nph, nir_if_last_else_block(nif));
      emit_pop(c, n);
   }
}

/* `if (c) {} else {E}` with no merge phi: one scope with the complemented flag (the else half of emit_if_scope alone) */
static void emit_if_inverted(struct ctx *c, nir_if *nif, struct cfctx cx)
{
   unsigned rc = cond_reg(c, nif);
   if (c->failed)
      return;
   unsigned n = agx3_opts.nest_apple ? 1 : cx.depth + 1;
   struct cfctx in = {cx.depth + 1, cx.in_loop, false, false, cx.brk ? cx.brk + 1 : 0};
   emit_flag(c, rc, valp(c, nif->condition.ssa, 0)->neg);
   EMIT(c, 602, OP_I(0), OP_F(0), OP_I(n));
   emit_list(c, &nif->else_list, in);
   emit_pop(c, n);
}

/* if / else with side effects below the top level, and any if deeper than nest 3 (Apple pushes every if with #1: nest 1..4 in GenerateMips*): Apple's form (oracle s11_oracle e1): `op602 #0, FLAG0, #1`  T  `op595 #W, FLAGTRUE, #1` (the lanes of T leave, the lanes that failed the
 * push enter)  E  `op597 #W, #1`. The push carries #1 although the scope is the second one open (Apple writes #1 for every if scope; the pop count equals it). */
static void emit_if_else1(struct ctx *c, nir_if *nif, struct cfctx cx, bool need_else)
{
   nir_block *merge = next_block(&nif->cf_node);
   nir_phi_instr *phis[AGX3_MAXPHI];
   unsigned dst[AGX3_MAXPHI], nph = collect_phis(c, merge, phis);
   if (c->failed)
      return;
   for (unsigned q = 0; q < nph; q++) {
      dst[q] = agx3_new_vreg(c->f);
      *valp(c, &phis[q]->def, 0) = (struct val){.k = VK_REG, .b = false, .v = dst[q]};
      c->phi_done[phis[q]->def.index] = 1;
   }
   unsigned rc = cond_reg(c, nif);
   if (c->failed)
      return;
   struct cfctx in = {cx.depth + 1, cx.in_loop, false, false, cx.brk ? cx.brk + 1 : 0};
   emit_flag(c, rc, !valp(c, nif->condition.ssa, 0)->neg);
   EMIT(c, 602, OP_I(0), OP_F(0), OP_I(1));
   emit_list(c, &nif->then_list, in);
   emit_arm_copies(c, phis, dst, nph, nir_if_last_then_block(nif));
   if (need_else) {
      EMIT(c, 595, OP_I(AGX3_POP_WORD), OP_FTRUE(), OP_I(1));
      emit_list(c, &nif->else_list, in);
      emit_arm_copies(c, phis, dst, nph, nir_if_last_else_block(nif));
   }
   emit_pop(c, 1);
}

/* if-conversion: both arms run in every lane, every merge phi is an isel on the condition */
static void emit_if_flat(struct ctx *c, nir_if *nif, struct cfctx cx)
{
   nir_block *merge = next_block(&nif->cf_node);
   nir_phi_instr *phis[AGX3_MAXPHI];
   unsigned nph = collect_phis(c, merge, phis);
   if (c->failed)
      return;
   for (unsigned q = 0; q < nph; q++)
      c->phi_done[phis[q]->def.index] = 1;
   struct cfctx in = cx;
   in.force_flat = true;
   in.loop_level = false;
   emit_list(c, &nif->then_list, in);
   emit_list(c, &nif->else_list, in);
   if (c->failed)
      return;
   for (unsigned q = 0; q < nph; q++) {
      nir_phi_src *pt = phi_src_of(phis[q], nir_if_last_then_block(nif));
      nir_phi_src *pe = phi_src_of(phis[q], nir_if_last_else_block(nif));
      if (!pt || !pe) {
         unsup(c, "internal: if-converted phi without two sources");
         return;
      }
      struct val tv = phi_val(c, pt), fv = phi_val(c, pe), cv = *valp(c, nif->condition.ssa, 0);
      if (c->failed)
         return;
      if ((tv.b || fv.b) && !tv.neg && !fv.neg) {
         /* GG6T (TESS, retired PKG206: this was gg_mask bit 30): a boolean side as NIR's 0 / ~0 word (0 - b, as a stored boolean), the phi is then an ordinary 32-bit value */
         struct val *sv[2] = {&tv, &fv};
         for (unsigned k = 0; k < 2; k++)
            if (sv[k]->b) {
               unsigned z = mat_const(c, 0), b0, w = agx3_new_vreg(c->f);
               gather(c, sv[k], 1, &b0);
               EMIT(c, 12592, OP_D(w), OP_I(0), OP_S(z), OP_I(0), OP_S(b0), OP_I(0));
               *sv[k] = (struct val){.k = VK_REG, .b = false, .v = w};
            }
      }
      if (tv.b || fv.b) {
         unsup(c, "boolean phi (hardware compares give 0/1, NIR's true is ~0)");
         return;
      }
      struct val t3[3] = {cv, tv, fv};
      unsigned r[3];
      gather(c, t3, 3, r);
      unsigned d = agx3_new_vreg(c->f);
      if (cv.neg) {
         unsigned t = r[1];
         r[1] = r[2];
         r[2] = t;
      }
      EMIT(c, 12290, OP_D(d), OP_I(0), OP_I(0xc), OP_S(r[0]), OP_I(0), OP_I(0), OP_S(r[2]), OP_I(0), OP_S(r[1]), OP_I(0));
      *valp(c, &phis[q]->def, 0) = (struct val){.k = VK_REG, .b = false, .v = d};
   }
}

/* section 18: the exit-phi copies of a break of the innermost loop whose jump is in block `pred` (see ctx.xphi) */
static void emit_exit_copies(struct ctx *c, nir_block *pred)
{
   if (!c->nx)
      return;
   struct agx3_op ops[AGX3_MAX_OPS];
   unsigned n = 0;
   for (unsigned q = 0; q < c->nx; q++) {
      ops[n++] = OP_S(c->xdst[q]);
      ops[n++] = OP_I(0);
      if (n == 12 || q + 1 == c->nx) {
         agx3_emit(c->f, 0, AGX3_ID_VUSE, n, ops);
         n = 0;
      }
   }
   struct pcopy m[AGX3_MAXPHI];
   for (unsigned q = 0; q < c->nx; q++) {
      nir_phi_src *ps = phi_src_of(c->xphi[q], pred);
      if (!ps) {
         unsup(c, "internal: loop-exit phi without a source from a break");
         return;
      }
      struct val v = phi_val(c, ps);
      if (v.b) {
         unsup(c, "boolean loop-exit phi (hardware compares give 0/1, NIR's true is ~0)");
         return;
      }
      m[q] = (struct pcopy){c->xdst[q], v, false};
   }
   emit_pcopy(c, m, c->nx);
}

/* the break instruction of a break-if: depth numbering `op599 #depth`; section 18: `op599 #2` at the loop's own level, `op593 #(2 + if scopes)` inside if scopes of the loop */
static void emit_break_op(struct ctx *c, struct cfctx cx)
{
   if (!agx3_opts.nest_apple)
      EMIT(c, 599, OP_I(0), OP_F(0), OP_I(cx.depth));
   else if (cx.brk <= 2)
      EMIT(c, 599, OP_I(0), OP_F(0), OP_I(2));
   else
      EMIT(c, 593, OP_I(0), OP_F(0), OP_I(cx.brk));
}

/* `if (c) {break} else {R}` / `if (c) {R} else {break}` directly in the loop body (section 18: also inside if scopes of the loop) */
static void emit_break_if(struct ctx *c, nir_if *nif, struct cfctx cx, bool then_breaks)
{
   nir_block *merge = next_block(&nif->cf_node);
   struct exec_list *rest = then_breaks ? &nif->else_list : &nif->then_list;
   nir_block *rest_last = then_breaks ? nir_if_last_else_block(nif) : nir_if_last_then_block(nif);
   nir_foreach_phi(phi, merge) {
      if (!phi_ok(c, phi))
         return;
      nir_phi_src *ps = phi_src_of(phi, rest_last);
      if (phi_nsrc(phi) != 1 || !ps) {
         unsup(c, "phi at the merge of a break-if with a source from the break arm (loop exit value) %s", REFUSE_E4);
         return;
      }
   }
   /* the break arm's pure ALU (if any) runs in every lane before the break: only the lanes that leave use its values (after the
    * loop), and a lane that leaves recomputes them in the iteration in which it leaves */
   c->in_break_arm = true;
   emit_block(c, nir_cf_node_as_block(exec_node_data(nir_cf_node, exec_list_get_head(then_breaks ? &nif->then_list : &nif->else_list), node)));
   c->in_break_arm = false;
   if (c->failed)
      return;
   unsigned rc = cond_reg(c, nif);
   if (c->failed)
      return;
   emit_exit_copies(c, then_breaks ? nir_if_last_then_block(nif) : nir_if_last_else_block(nif));
   if (c->failed)
      return;
   emit_flag(c, rc, then_breaks ^ valp(c, nif->condition.ssa, 0)->neg);
   emit_break_op(c, cx);
   struct cfctx in = cx;
   emit_list(c, rest, in);
   if (c->failed)
      return;
   nir_foreach_phi(phi, merge) {
      nir_phi_src *ps = phi_src_of(phi, rest_last);
      *valp(c, &phi->def, 0) = phi_val(c, ps);
      c->phi_done[phi->def.index] = 1;
   }
}

/* section 18: a list whose last node is a block ending in `break` and that has no other jump (nested ifs included) */
static bool arm_ends_in_break(struct exec_list *l)
{
   if (exec_list_is_empty(l))
      return false;
   nir_cf_node *last = exec_node_data(nir_cf_node, exec_list_get_tail(l), node);
   if (last->type != nir_cf_node_block || !nir_block_ends_in_break(nir_cf_node_as_block(last)))
      return false;
   foreach_list_typed(nir_cf_node, n, node, l) {
      if (n == last)
         break;
      if (n->type == nir_cf_node_block) {
         nir_foreach_instr(i, nir_cf_node_as_block(n))
            if (i->type == nir_instr_type_jump)
               return false;
      } else if (n->type == nir_cf_node_if) {
         nir_if *x = nir_cf_node_as_if(n);
         if (list_has_jump(&x->then_list) || list_has_jump(&x->else_list))
            return false;
      }
   }
   return true;
}

/* a jump other than break anywhere in the list (loops excluded: their breaks are their own) */
static bool list_has_other_jump(struct exec_list *l)
{
   foreach_list_typed(nir_cf_node, n, node, l) {
      if (n->type == nir_cf_node_block) {
         nir_foreach_instr(i, nir_cf_node_as_block(n))
            if (i->type == nir_instr_type_jump && nir_instr_as_jump(i)->type != nir_jump_break)
               return true;
      } else if (n->type == nir_cf_node_if) {
         nir_if *x = nir_cf_node_as_if(n);
         if (list_has_other_jump(&x->then_list) || list_has_other_jump(&x->else_list))
            return true;
      }
   }
   return false;
}

/* section 18: `if (c) {S; break} else {R}` (or the mirror) inside a loop, S with side effects: Apple's shape (oracle csnest_mix) closes the scope of S before the break: `push #1 (c)  S  pop #1`,
 * then the break of the same lanes at the enclosing level (op599 #2 at the loop's own level, op593 #(2 + if scopes) below it), then R at the enclosing level (the lanes that stay) */
static void emit_break_scope(struct ctx *c, nir_if *nif, struct cfctx cx, bool then_breaks)
{
   nir_block *merge = next_block(&nif->cf_node);
   struct exec_list *rest = then_breaks ? &nif->else_list : &nif->then_list, *arm = then_breaks ? &nif->then_list : &nif->else_list;
   nir_block *rest_last = then_breaks ? nir_if_last_else_block(nif) : nir_if_last_then_block(nif);
   nir_block *arm_last = then_breaks ? nir_if_last_then_block(nif) : nir_if_last_else_block(nif);
   nir_foreach_phi(phi, merge) {
      if (!phi_ok(c, phi))
         return;
      if (phi_nsrc(phi) != 1 || !phi_src_of(phi, rest_last)) {
         unsup(c, "internal: phi at the merge of a break scope with a source from the break arm");
         return;
      }
   }
   unsigned rc = cond_reg(c, nif);
   if (c->failed)
      return;
   bool br_ne = then_breaks ^ valp(c, nif->condition.ssa, 0)->neg;
   struct cfctx in = {cx.depth + 1, cx.in_loop, false, false, cx.brk + 1};
   emit_flag(c, rc, br_ne);
   EMIT(c, 602, OP_I(0), OP_F(0), OP_I(1));
   c->in_break_arm = true;                 /* the arm's own final `break` is the jump emitted below */
   emit_list(c, arm, in);
   c->in_break_arm = false;
   emit_pop(c, 1);
   if (c->failed)
      return;
   emit_exit_copies(c, arm_last);
   if (c->failed)
      return;
   emit_flag(c, rc, br_ne);
   emit_break_op(c, cx);
   emit_list(c, rest, cx);
   if (c->failed)
      return;
   nir_foreach_phi(phi, merge) {
      *valp(c, &phi->def, 0) = phi_val(c, phi_src_of(phi, rest_last));
      c->phi_done[phi->def.index] = 1;
   }
}

/* section 18 (AGX3C_NEST_APPLE): the if of emit_if with Apple's amounts. The if-conversion choices are the depth numbering's; what it refused (depth > 3, else at nest >= 2 with side effects,
 * scopes deep in a loop, breaks inside if scopes) is a #1 scope, an op595 else, a break scope */
static void emit_if_apple(struct ctx *c, nir_if *nif, struct cfctx cx)
{
   bool imp_t, imp_e;
   bool tb = arm_is_break(&nif->then_list, &imp_t), eb = arm_is_break(&nif->else_list, &imp_e);
   bool tbs = !tb && arm_ends_in_break(&nif->then_list), ebs = !eb && arm_ends_in_break(&nif->else_list);
   if (list_has_other_jump(&nif->then_list) || list_has_other_jump(&nif->else_list)) {
      unsup(c, "continue / return inside an if (lowered in NIR; a leftover one needs the open-questions list E5)");
      return;
   }
   if (tb || eb || tbs || ebs) {
      if (!cx.in_loop || cx.force_flat) {
         unsup(c, "internal: break outside a loop or in an if-converted region");
         return;
      }
      if ((tb || tbs) && (eb || ebs)) {
         unsup(c, "both arms of an if end in a break");
         return;
      }
      bool then_breaks = tb || tbs;
      if ((tb && !imp_t) || (eb && !imp_e))
         emit_break_if(c, nif, cx, then_breaks);
      else
         emit_break_scope(c, nif, cx, then_breaks);
      return;
   }
   bool pure = list_pure(&nif->then_list) && list_pure(&nif->else_list);
   bool merge_phis = next_block(&nif->cf_node) && nir_first_phi_in_block(next_block(&nif->cf_node));
   if (!pure && !merge_phis && !list_has_work(&nif->then_list) && list_has_work(&nif->else_list) && !cx.force_flat) {
      emit_if_inverted(c, nif, cx);
      return;
   }
   bool need_else = list_has_work(&nif->else_list) || merge_phis;
   unsigned n = cx.depth + 1;
   bool flat = cx.force_flat || (cx.in_loop && !agx3_opts.allow_unproven) || (!agx3_opts.allow_unproven && (n > AGX3_MAX_NEST || (need_else && n >= 2)));
   if (flat && pure) {
      emit_if_flat(c, nif, cx);
      return;
   }
   if (need_else)
      emit_if_else1(c, nif, cx, true);
   else
      emit_if_scope(c, nif, cx, false);
}

static void emit_if(struct ctx *c, nir_if *nif, struct cfctx cx)
{
   if (agx3_opts.nest_apple) {
      emit_if_apple(c, nif, cx);
      return;
   }
   bool imp_t, imp_e;
   bool tb = arm_is_break(&nif->then_list, &imp_t), eb = arm_is_break(&nif->else_list, &imp_e);
   if (tb || eb) {
      if (!cx.loop_level) {
         unsup(c, "break inside an if that is not directly in the loop body %s", REFUSE_E4);
         return;
      }
      if ((tb && eb) || (tb && imp_t) || (eb && imp_e)) {
         unsup(c, "an arm with side effects that ends in a break (it would need an if scope inside the loop) %s", REFUSE_E4);
         return;
      }
      nir_block *after = next_block(&c->cur_loop->cf_node);
      if (after && nir_first_phi_in_block(after)) {
         unsup(c, "phi at the exit of a loop with a break (the break arm would need a masked copy scope) %s", REFUSE_E4);
         return;
      }
      emit_break_if(c, nif, cx, tb);
      return;
   }
   if (list_has_jump(&nif->then_list) || list_has_jump(&nif->else_list)) {
      unsup(c, "break / continue / return inside an if that is not a plain break arm %s", REFUSE_E4);
      return;
   }
   bool pure = list_pure(&nif->then_list) && list_pure(&nif->else_list);
   bool merge_phis = next_block(&nif->cf_node) && nir_first_phi_in_block(next_block(&nif->cf_node));
   if (!pure && !merge_phis && !list_has_work(&nif->then_list) && list_has_work(&nif->else_list) && !cx.force_flat && !cx.in_loop) {
      emit_if_inverted(c, nif, cx);         /* `if (c) {} else {E}` (a lowered `if (c) return;`) is the scope `if (!c) {E}` */
      return;
   }
   bool need_else = list_has_work(&nif->else_list) || merge_phis;
   unsigned n = cx.depth + 1;
   bool flat = false;
   if (cx.force_flat)
      flat = true;
   else if (cx.in_loop && !agx3_opts.allow_unproven)
      flat = true;
   else if (!agx3_opts.allow_unproven && (n > AGX3_MAX_NEST || (need_else && n >= 2)))
      flat = true;
   if (flat && !pure && (need_else || n > AGX3_MAX_NEST) && n >= 2 && !cx.in_loop && !cx.force_flat) {
      emit_if_else1(c, nif, cx, need_else);
      return;
   }
   if (flat) {
      if (!pure && cx.in_loop && !cx.force_flat && n <= AGX3_MAX_NEST + 1) {
         /* E3 (g_k_cfloop, capture session G): Apple's compute kernels push if scopes with a memory access in the arm inside loops, down to three scopes deep, every one with the immediate 1
          * (`op602 #0, FLAGn, #1` ... `op595 #W, FLAGTRUE, #1` ... `op597 #W, #1`, three pops in a row close three scopes): the nest operand of an if inside a loop is 1 whatever the depth */
         emit_if_scope(c, nif, cx, need_else);
         return;
      }
      if (!pure) {
         if (cx.in_loop)
            unsup(c, "if with memory access in an arm inside a loop nested deeper than 4 %s", REFUSE_IFLOOP);
         else if (n > AGX3_MAX_NEST)
            unsup(c, "if nested deeper than 3 %s", REFUSE_NEST);
         else
            unsup(c, "else arm at nest %u with side effects %s", n, REFUSE_NEST);
         return;
      }
      emit_if_flat(c, nif, cx);
      return;
   }
   emit_if_scope(c, nif, cx, need_else);
}

static void emit_loop(struct ctx *c, nir_loop *loop, struct cfctx cx)
{
   /* a loop inside a loop (directly or inside the loop's #1 if scopes, as NIR's rotated guard `if (m > 0) loop` gives): Apple's inner loop `op602 #0, FLAGTRUE, #2` / breaks #2 /
    * `op597 #W, #2` whatever the depth (oracle s11_oracle n2: inner guard op603 #1, inner loop #2 inside the outer loop #2). Two loop levels at most. */
   bool inner = cx.in_loop;
   if (!agx3_opts.allow_unproven && !agx3_opts.nest_apple && ((inner && c->loop_level >= 2) || (!inner && cx.depth > 1))) {
      unsup(c, inner ? "loop nested in a loop nested in a loop %s" : "loop inside an if of nest >= 2 %s", REFUSE_NEST);
      return;
   }
   if (nir_loop_has_continue_construct(loop)) {
      unsup(c, "loop with a continue construct (the open-questions list E5)");
      return;
   }
   nir_block *pre = nir_cf_node_prev(&loop->cf_node)->type == nir_cf_node_block ? nir_cf_node_as_block(nir_cf_node_prev(&loop->cf_node)) : NULL;
   nir_block *header = nir_loop_first_block(loop), *last = nir_loop_last_block(loop);
   nir_block *after = next_block(&loop->cf_node);
   if (!pre) {
      unsup(c, "internal: loop without a preheader block");
      return;
   }
   if (after && nir_first_phi_in_block(after) && !agx3_opts.nest_apple) {
      unsup(c, "phi at the exit of a loop %s", REFUSE_E4);
      return;
   }
   /* section 18: exit phis get a register each (written at every break, see ctx.xphi), 0 before the loop so the VUSE in front of the first break reads a defined value */
   nir_phi_instr *xphi[AGX3_MAXPHI];
   unsigned xdst[AGX3_MAXPHI], nx = collect_phis(c, after, xphi);
   if (c->failed)
      return;
   for (unsigned q = 0; q < nx; q++) {
      xdst[q] = agx3_new_vreg(c->f);
      *valp(c, &xphi[q]->def, 0) = (struct val){.k = VK_REG, .b = false, .v = xdst[q]};
      c->phi_done[xphi[q]->def.index] = 1;
   }
   nir_phi_instr *phis[AGX3_MAXPHI];
   unsigned P[AGX3_MAXPHI], nph = collect_phis(c, header, phis);
   if (c->failed)
      return;
   struct pcopy m[AGX3_MAXPHI];
   for (unsigned q = 0; q < nph; q++) {
      nir_phi_src *ps = phi_src_of(phis[q], pre);
      if (phi_nsrc(phis[q]) != 2 || !ps || !phi_src_of(phis[q], last)) {
         unsup(c, "loop header phi with a source from a continue jump or more than two sources (the open-questions list E5)");
         return;
      }
      P[q] = agx3_new_vreg(c->f);
      *valp(c, &phis[q]->def, 0) = (struct val){.k = VK_REG, .b = false, .v = P[q]};
      c->phi_done[phis[q]->def.index] = 1;
      struct val v = phi_val(c, ps);
      if (v.b) {
         unsup(c, "boolean loop phi (hardware compares give 0/1, NIR's true is ~0)");
         return;
      }
      m[q] = (struct pcopy){P[q], v, false};
   }
   emit_pcopy(c, m, nph);
   for (unsigned q = 0; q < nx; q++)
      EMIT(c, 574, OP_D(xdst[q]), OP_I(0));
   unsigned n = inner ? 2 : cx.depth + 1, lab = c->nlabel++;
   unsigned body_depth = n;                           /* the depth numbering: breaks of this loop carry its nest number (cfctx.depth) */
   if (agx3_opts.nest_apple) {
      n = 2;                                          /* section 18: a loop adds 2 at any depth; the body keeps the structural depth (barrier and if-conversion rules) */
      body_depth = cx.depth + 1;
   }
   EMIT(c, 602, OP_I(0), OP_FTRUE(), OP_I(n));
   EMIT(c, AGX3_ID_LABEL, OP_L(lab));
   nir_loop *saved = c->cur_loop;
   c->cur_loop = loop;
   c->loop_level++;
   unsigned saved_n = c->cur_loop_n;
   c->cur_loop_n = body_depth;
   nir_phi_instr **saved_xphi = c->xphi;
   unsigned *saved_xdst = c->xdst, saved_nx = c->nx;
   c->xphi = xphi;
   c->xdst = xdst;
   c->nx = nx;
   struct cfctx in = {body_depth, true, true, false, agx3_opts.nest_apple ? 2 : 0};
   emit_list(c, &loop->body, in);
   c->xphi = saved_xphi;
   c->xdst = saved_xdst;
   c->nx = saved_nx;
   c->cur_loop_n = saved_n;
   c->loop_level--;
   c->cur_loop = saved;
   if (c->failed)
      return;
   for (unsigned q = 0; q < nph; q++) {
      nir_phi_src *ps = phi_src_of(phis[q], last);
      struct val v = phi_val(c, ps);
      if (v.b) {
         unsup(c, "boolean loop phi (hardware compares give 0/1, NIR's true is ~0)");
         return;
      }
      m[q] = (struct pcopy){P[q], v, false};
   }
   emit_pcopy(c, m, nph);
   EMIT(c, 478, OP_I(0), OP_L(lab));
   emit_pop(c, n);
}

static void emit_block(struct ctx *c, nir_block *block)
{
   const void *outer = c->cur_blk;
   c->cur_blk = block;
   nir_foreach_instr(instr, block) {
      switch (instr->type) {
      case nir_instr_type_load_const: {
         nir_load_const_instr *lc = nir_instr_as_load_const(instr);
         if (lc->def.bit_size != 32 && lc->def.bit_size != 16 && lc->def.bit_size != 8) {
            unsup(c, "%u-bit constant", lc->def.bit_size);
            break;
         }
         for (unsigned k = 0; k < lc->def.num_components && k < 4; k++)
            *valp(c, &lc->def, k) = (struct val){.k = VK_CONST, .b = false,
                                                 .v = lc->def.bit_size == 32 ? lc->value[k].u32 : lc->def.bit_size == 16 ? lc->value[k].u16 : lc->value[k].u8};
         break;
      }
      case nir_instr_type_undef:
         if (c->frag || c->vert) {              /* s1a: an undefined colour component must not become a silent 0 */
            for (unsigned k = 0; k < nir_instr_as_undef(instr)->def.num_components && k < 4; k++)
               *valp(c, &nir_instr_as_undef(instr)->def, k) = (struct val){.k = VK_UNDEF};
            break;
         }
         *valp(c, &nir_instr_as_undef(instr)->def, 0) = (struct val){.k = VK_CONST, .b = false, .v = 0};
         break;
      case nir_instr_type_alu:
         isel_alu(c, nir_instr_as_alu(instr));
         break;
      case nir_instr_type_intrinsic:
         isel_intrinsic(c, nir_instr_as_intrinsic(instr));
         break;
      case nir_instr_type_phi: {
         nir_phi_instr *phi = nir_instr_as_phi(instr);
         if (!c->phi_done[phi->def.index])
            unsup(c, "internal: a phi that is neither an if-merge nor a loop-header phi");
         break;
      }
      case nir_instr_type_jump:
         if (c->in_break_arm && nir_instr_as_jump(instr)->type == nir_jump_break)
            break;
         unsup(c, nir_instr_as_jump(instr)->type == nir_jump_break
                     ? "break that is not a plain break arm of an if directly in the loop body %s"
                     : "continue / return jump (they are lowered in NIR; a leftover one needs the open-questions list E5) %s",
               nir_instr_as_jump(instr)->type == nir_jump_break ? REFUSE_E4 : "");
         break;
      default:
         if (c->tex_on && (instr->type == nir_instr_type_tex || instr->type == nir_instr_type_deref)) {
            if (instr->type == nir_instr_type_tex)
               for (unsigned k = 0; k < 4; k++)
                  *valp(c, &nir_instr_as_tex(instr)->def, k) = (struct val){.k = VK_REG, .v = c->tex_v[k]};
            break;
         }
         if (!c->frag && !c->vert && instr->type == nir_instr_type_tex) {
            isel_tex_cs(c, nir_instr_as_tex(instr));
            break;
         }
         if (!c->frag && !c->vert && instr->type == nir_instr_type_deref) {
            const struct glsl_type *t = nir_instr_as_deref(instr)->type;
            while (glsl_type_is_array(t))
               t = glsl_get_array_element(t);
            if (glsl_type_is_image(t) || glsl_type_is_texture(t) || glsl_type_is_sampler(t))
               break;                        /* E1: consumed by the texture / image instruction (res_index) */
         }
         if (c->ps_img && instr->type == nir_instr_type_deref) {
            const struct glsl_type *t = nir_instr_as_deref(instr)->type;
            while (glsl_type_is_array(t))
               t = glsl_get_array_element(t);
            if (glsl_type_is_image(t))
               break;                        /* CAPIMPL5: consumed by the image instruction (ps_img_index) */
         }
         if (((c->frag && c->ps_gentex) || c->vtex) && instr->type == nir_instr_type_tex) {
            isel_tex_cs(c, nir_instr_as_tex(instr));
            break;
         }
         if (((c->frag && c->ps_gentex) || c->vtex) && instr->type == nir_instr_type_deref) {
            const struct glsl_type *t = nir_instr_as_deref(instr)->type;
            while (glsl_type_is_array(t))
               t = glsl_get_array_element(t);
            if (glsl_type_is_texture(t) || glsl_type_is_sampler(t))
               break;                        /* consumed by the texture instruction (res_index) */
         }
         if (instr->type == nir_instr_type_tex && c->frag) {
            unsup(c, "texture sample in a fragment shader (the coordinates go through `f32mul` into a uniform register, as the captured fs_tex does) %s", E21_1);
            break;
         }
         if (instr->type == nir_instr_type_deref) {
            const struct glsl_type *t = nir_instr_as_deref(instr)->type;
            while (glsl_type_is_array(t))
               t = glsl_get_array_element(t);
            if (glsl_type_is_image(t) || glsl_type_is_texture(t) || glsl_type_is_sampler(t)) {
               unsup(c, "texture / image resource in a %s shader: sample, load and store of textures and RW images have captures but no hardware-passed form outside the one-texture pixel template "
                        "(gpudb ops 15677 smp, 16445 smp-int, 11840 imgwblk: status S / P, hw_proven 0; descriptor ABI of the compute stage unknown) [%s]",
                     c->vert ? "vertex" : "compute", glsl_get_type_name(t));
               break;
            }
         }
         unsup(c, "NIR instruction type %d (%s)", (int)instr->type,
               instr->type == nir_instr_type_deref ? "a variable access that was not lowered to memory operations: shared (workgroup) or function-local arrays / structs" :
               instr->type == nir_instr_type_call ? "a function call" : instr->type == nir_instr_type_tex ? "a texture instruction" : "no rule for it");
         break;
      }
      if (c->failed)
         break;
   }
   c->cur_blk = outer;
}

/* pixel programs: Apple's pixwait #0x1 #0x200 is never inside or behind control flow. In all 637 fragment programs of gpudb (corpora 3, G, O) it comes before the first
 * if / loop instruction; with control flow it sits in front of the first top-level scope (oracle: gpubench ps_alu, PSSimpleBlurU / V, mainBlur, PostPS, UberPixelShader).
 * Ours left it in the colour tail behind the scopes, and the first such program on the M5 (gpubench alu_1080p, M2-PREP 63) hung the GPU. */
static void emit_list(struct ctx *c, struct exec_list *list, struct cfctx cx)
{
   unsigned saved_depth = c->depth;
   c->depth = cx.depth;
   foreach_list_typed(nir_cf_node, node, node, list) {
      if (c->frag && !c->ps_pixwait && !c->blend_head && (c->ps_gentex || !agx3_opts.frag_tail) && !c->depth && !c->loop_level && node->type != nir_cf_node_block) {
         EMIT(c, 14764, OP_I(0), OP_I(1), OP_I(0x200));
         c->ps_pixwait = true;
      }
      switch (node->type) {
      case nir_cf_node_block:
         emit_block(c, nir_cf_node_as_block(node));
         break;
      case nir_cf_node_if:
         if (c->vert) {
            unsup(c, "control flow in a vertex program (captured only in vs_geo; nothing here keeps the fixed fetch / output templates valid across a scope; E23.7)");
            break;
         }
         emit_if(c, nir_cf_node_as_if(node), cx);
         break;
      case nir_cf_node_loop:
         if (c->vert) {
            unsup(c, "control flow in a vertex program (E23.7)");
            break;
         }
         emit_loop(c, nir_cf_node_as_loop(node), cx);
         break;
      default:
         unsup(c, "cf node type %d", (int)node->type);
      }
      if (c->failed)
         break;
   }
   c->depth = saved_depth;
}

/* S6: the argument words get their uniform numbers: raw slots start after the highest buffer slot (and at 2); word j = U(2 * first + j) */
/* section 14: the threadgroup base word (agx3_binding.h AGX3_CS_UNI_TGBASE) = U<2 * max(nslots, 2)>, nslots = the pointer-table slots of the program (buffers, pairs, raw arguments: what
 * agx3_ra computes as info->nbuf); operands carry off = 2 until here */
static void fix_tgbase(struct agx3_func *f)
{
   if (!f->tg_base && !f->arr_words && !f->img_nwords)
      return;
   unsigned nbuf = 0, np = (f->cs_pairs & 1) + (f->cs_pairs >> 1 & 1) + (f->cs_pairs >> 2 & 1);
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         const struct agx3_instr *i = &f->blocks[b].ins[k];
         const struct agx3_opinfo *oi = agx3_opinfo(i->id);
         for (unsigned q = 0; oi && q < i->nops && oi->pattern[q]; q++)
            if (oi->pattern[q] == 'B' && i->ops[q].kind == OPK_UNI && i->id != 606 && i->ops[q].v / 2 + 1 > nbuf)
               nbuf = i->ops[q].v / 2 + 1;
      }
   if (np > nbuf)
      nbuf = np;
   if (f->arg_words && f->arg_first_slot + (f->arg_words + 1) / 2 > nbuf)
      nbuf = f->arg_first_slot + (f->arg_words + 1) / 2;
   unsigned hslot = nbuf;                 /* UAVATOM1 (oracle k_add / k_xchg: the handle word of the RW texture sits at U(2 * pairs-and-buffers), behind the last buffer pair): the slots of the image handle words */
   if (f->img_nwords) {
      f->img_slot = hslot + 1;
      nbuf += (f->img_nwords + 1) / 2;
   }
   unsigned aslot = nbuf;                 /* section 15: the array clamp words take the slot after the buffers (binding class 7), the threadgroup qword follows */
   if (f->arr_words) {
      f->arr_slot = aslot + 1;
      nbuf++;
   }
   if (nbuf < 2)
      nbuf = 2;
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++)
         for (unsigned q = 0; q < f->blocks[b].ins[k].nops; q++) {
            struct agx3_op *o = &f->blocks[b].ins[k].ops[q];
            if (o->kind == OPK_UNI && o->off == 2) {
               o->v = 2 * nbuf;
               o->off = 0;
            } else if (o->kind == OPK_UNI && o->off == 5) {
               o->v = 2 * hslot + o->v;
               o->off = 0;
            } else if (o->kind == OPK_UNI && (o->off == 3 || o->off == 4)) {
               o->v = 2 * aslot + (o->off - 3);
               o->off = 0;
            }
         }
}

static bool fix_args(struct agx3_func *f, char *err, size_t errsz)
{
   if (!f->arg_words)
      return true;
   unsigned nbuf = 2, np = (f->cs_pairs & 1) + (f->cs_pairs >> 1 & 1) + (f->cs_pairs >> 2 & 1);
   if (np > nbuf)
      nbuf = np;                  /* E1: the raw argument slots come after the descriptor pairs too */
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         const struct agx3_instr *i = &f->blocks[b].ins[k];
         const struct agx3_opinfo *oi = agx3_opinfo(i->id);
         for (unsigned q = 0; oi && q < i->nops && oi->pattern[q]; q++)
            if (oi->pattern[q] == 'B' && i->ops[q].kind == OPK_UNI && !i->ops[q].off && i->ops[q].v / 2 + 1 > nbuf)
               nbuf = i->ops[q].v / 2 + 1;
      }
   unsigned nslots = (f->arg_words + 1) / 2;
   if (nbuf + nslots > 8) {
      snprintf(err, errsz, "unsupported: %u buffer slots plus %u raw argument slots exceed the 8 pointer-table slots of the kernel table (ktabx: nbuf <= 8)", nbuf, nslots);
      return false;
   }
   f->arg_first_slot = nbuf;
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++)
         for (unsigned q = 0; q < f->blocks[b].ins[k].nops; q++) {
            struct agx3_op *o = &f->blocks[b].ins[k].ops[q];
            if (o->kind == OPK_UNI && o->off == 1) {
               o->v += 2 * nbuf;
               o->off = 0;
            }
         }
   return true;
}

/* MSLOOP4: Apple's per-sample loop has no op602 FLAGTRUE push (see frag_msl_open): drop the marked push behind the last pass */
static void agx3_msl_elide_push(struct agx3_func *f)
{
   for (unsigned b = 0; b < f->nblocks; b++) {
      struct agx3_block *bl = &f->blocks[b];
      for (unsigned k = 0; k < bl->n; k++)
         if (bl->ins[k].id == 602 && (bl->ins[k].ops[0].imm & AGX3_MSL_ELIDE)) {
            memmove(&bl->ins[k], &bl->ins[k + 1], (bl->n - k - 1) * sizeof(bl->ins[0]));
            bl->n--;
            k--;
         }
   }
}

bool agx3_compile_shader(nir_shader *nir, struct agx3_func *out, struct agx3_shader_info *info,
                         char *err, size_t errsz)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   err[0] = 0;
   struct ctx c = {0};
   g_bt = 0;
   c.f = out;
   c.impl = impl;
   c.err = err;
   c.errsz = errsz;
   for (unsigned k = 0; k < SR_COUNT; k++)
      c.idx_vreg[k] = ~0u;
   c.vals = calloc(impl->ssa_alloc * 4, sizeof(struct val));
   c.phi_done = calloc(impl->ssa_alloc + 1, 1);
   analyse(&c);
   const struct agx3_rtfmt *rtfmt = NULL;
   c.frag = nir->info.stage == MESA_SHADER_FRAGMENT;
   if ((c.frag || nir->info.stage == MESA_SHADER_VERTEX))
      bindlim_scan(nir);
   if (c.frag) {
      rtfmt = agx3_opts.rt_format ? agx3_rtfmt_find(agx3_opts.rt_format) : NULL;
      if (!rtfmt)
         unsup(&c, "render target format '%s' (formats with a capture-derived pack / store epilogue: %s; the other captured formats (r_fmt_*, r3_fmt_*) are not tabled yet)",
               agx3_opts.rt_format ? agx3_opts.rt_format : "(none given)", agx3_rtfmt_list());
      else if (tex_scan(&c))
         frag_collect(&c);
      if (!c.failed && agx3_opts.ps_img_n) {
         c.ps_img = true;
         c.u_tex = AGX3_PS_IMG_U_TEX;
         c.u_img = AGX3_PS_IMG_U_IMG;
         c.u_smp = AGX3_PS_IMG_U_SMP;
         if (agx3_opts.ps_img_form & AGX3_PSF_EARLY) {       /* G7IMPLB2: no DepthOut pair in front (g7_psuav_r32s_early C: U0 read, U2 write, U4 samplers) */
            c.u_tex -= 2; c.u_img -= 2; c.u_smp -= 2;
         }
         if (agx3_opts.ps_img_form & AGX3_PSF_ATOMIC) {      /* S6-W2 (g7_psuav_cmpx C, oracle a_fragment_noresult_add): U0 block, U2 = the state table, U4 samplers; early: U0 table, U2 samplers; no write-state pair */
            const bool early = (agx3_opts.ps_img_form & AGX3_PSF_EARLY) != 0;
            c.u_tex = c.u_img = early ? 0 : 2;
            c.u_smp = early ? 2 : 4;
         }
         if (agx3_opts.ps_img_form & AGX3_PSF_WONLY) {       /* no read-state pair (g7_psuav_uavonly C: U0 block, U2 write, U4 samplers) */
            c.u_img -= 2; c.u_smp -= 2;
         }
         c.load_smp = AGX3_PS_IMG_LOAD_SMP;
      }
      if (!c.failed && rtfmt && agx3_opts.mrt_blend)
         frag_blend_prologue_mrt(&c);
      else if (!c.failed && rtfmt && agx3_opts.blend.enable)
         frag_blend_prologue(&c, rtfmt);
      if (!c.failed)
         frag_prologue(&c);
      if (!c.failed)
         c.msl = frag_msl_wanted(&c, nir, &c.msl_dep);
      if (c.msl) {
         c.msl_depth = agx3_opts.ps_uav_side != 0;
         if (c.msl_dep)
            frag_msl_open(&c);      /* the whole body runs inside the loop */
      } else if (!c.failed && agx3_opts.ms && !agx3_opts.smask && !frag_discards(nir) && frag_writes_colour(nir))
         frag_ms_read(&c);      /* MSCOLOR: the coverage half, read behind the interpolation preamble (Apple's rld16 SR_CVGINFO); behind a sample-mask frame it is read after the frame */
      if (!c.failed && agx3_opts.ps_uav_side && agx3_opts.ps_uav_early)
         frag_psuav_early(&c);
   }

   c.vert = nir->info.stage == MESA_SHADER_VERTEX;
   if (c.vert && (agx3_opts.gg_mask & AGX3_GG_CAPIMPL) && agx3_vert_samples(nir))
      vs_tex_scan(&c);
   if (c.vert)
      vert_prologue(&c);
   if (!c.frag && !c.vert)
      cs_tex_scan(&c);
   out->cs_pairs = c.cs_pairs;
   out->load_smp = c.load_smp;
   struct cfctx top = {0, false, false, false};
   if (c.msl && c.msl_open)
      top = (struct cfctx){1, true, false, false, 0};      /* MSLOOP4: the body is inside the loop's if scope */
   if (!c.failed)
      emit_list(&c, &impl->body, top);
   if (!c.failed && c.frag && agx3_opts.smask)
      frag_smask_frame(&c);      /* MSAAFIX3: behind the body, in front of the colour stores (where frag_discard puts its frame: the U0/4 copy cannot clobber a uniform the body still reads) */
   if (!c.failed && c.frag && agx3_opts.smask && agx3_opts.ms && frag_writes_colour(nir))
      frag_ms_read(&c);      /* MSCOLOR: the coverage the frame's cmsk left (oracle fs_smask_s4: the second rld SR_CVGINFO, after the frame's pixrel) */
   if (!c.failed && c.frag && c.ms_discard && frag_writes_colour(nir))
      frag_ms_read(&c);      /* MSCOLOR2: the coverage the discard frame's cmsk left (oracle disc_s4: the colour store reads its own SR_CVGINFO behind the frames) */
   if (!c.failed && c.frag)
      frag_epilogue(&c, rtfmt);
   if (!c.failed && c.vert)
      vert_epilogue(&c);
   if (!c.failed) {
      if (!c.vert)
         EMIT(&c, 706, OP_I(0));
      /* the shared index rlds go to the start of the kernel (the proven shape of `copy`) */
      struct agx3_block *b = &out->blocks[0];
      struct agx3_instr *tmp = malloc(b->n * sizeof(*tmp));
      unsigned n = 0;
      for (unsigned k = 0; k < c.nentry; k++)
         tmp[n++] = b->ins[c.entry[k]];
      for (unsigned i = 0; i < b->n; i++) {
         bool is_entry = false;
         for (unsigned k = 0; k < c.nentry; k++)
            is_entry |= c.entry[k] == i;
         if (!is_entry)
            tmp[n++] = b->ins[i];
      }
      memcpy(b->ins, tmp, n * sizeof(*tmp));
      free(tmp);
   }
   bool used_barrier = c.used_barrier;
   free(c.vals);
   free(c.skip);
   free(c.nuses);
   free(c.struct_uses);
   free(c.use_shift);
   free(c.fold_uses);
   free(c.phi_done);
   if (c.failed)
      return false;
   agx3_peephole(out);
   if (c.frag && c.ps_gentex && !c.blend_const)
      out->tex8 = c.tex8;
   if (out->tex8 & AGX3_TEX8_LOADSFIRST)
      agx3_loads_first(out);
   if (out->tex8 & AGX3_TEX8_HOIST)
      agx3_tex_hoist(out);
   if (agx3_func_has_cf(out) && !agx3_cf_build(out, err, errsz))
      return false;
   if (!agx3_validate_cf(out, err, errsz) && !agx3_opts.test_skip_validate)
      return false;
   if (!fix_args(out, err, errsz))
      return false;
   fix_tgbase(out);
   if (!agx3_ra(out, err, errsz))
      return false;
   agx3_lower_pseudo(out);
   agx3_lastuse(out);
   if (!agx3_waits(out, err, errsz)) {
      if (getenv("AGX3C_DEBUG"))
         agx3_print_func(stderr, out, "after a wait-pass refusal");
      return false;
   }
   if ((!agx3_validate_ra(out, err, errsz) || !agx3_validate_lastuse(out, err, errsz) || !agx3_validate_waits(out, err, errsz) ||
        !agx3_validate_spill(out, err, errsz)) &&
       !agx3_opts.test_skip_validate)
      return false;
   if (c.msl && c.msl_open == false)
      agx3_msl_elide_push(out);
   if (c.frag && !agx3_opts.frag_tail && !c.blend_tile) {   /* render programs: every captured fragment program has 0x40 in the flags word of its first instruction (census, tests/test_s1a_*) */
      struct agx3_instr *i0 = &out->blocks[0].ins[0];
      i0->ops[agx3_flags_index(i0)].imm |= 0x40;
   }
   agx3_fill_info(out, info);
   info->tgmem_bytes = nir->info.shared_size;
   info->uses_barrier = used_barrier;
   if (c.vert) {
      memset(&agx3_vinfo, 0, sizeof agx3_vinfo);
      for (unsigned k = 0; k < agx3_vabi.nin; k++)
         if (c.vin_v[k] != ~0u) {
            agx3_vinfo.in_loc[agx3_vinfo.nin] = agx3_vabi.in[k].loc;
            agx3_vinfo.in_comp[agx3_vinfo.nin++] = agx3_vabi.in[k].comp;
         }
      for (unsigned k = 0; k < agx3_vabi.nout; k++) {
         agx3_vinfo.out_loc[agx3_vinfo.nout] = agx3_vabi.out[k].loc;
         agx3_vinfo.out_comp[agx3_vinfo.nout++] = agx3_vabi.out[k].comp;
      }
   }
   if (c.frag) {
      info->fragment = true;
      info->frag_nslots = c.nslots;
      info->frag_slot_base = c.slot_base;
      info->frag_gentex = c.ps_gentex;
      info->frag_zero_word = c.f->ps_discard || c.smask_frame;      /* MSRAST: Apple's [[sample_mask]] program (r3_ms4_smask) takes the discard program's pipeline words: FR2 PunchThrough + flag_26, the pixel ESL's 0x97 end and 0x27 word */
      info->frag_depth_out = c.f->ps_depth;
      info->frag_tmask = c.ftmask;
      info->frag_tex_on = c.tex_on; info->frag_tex_loc = c.tex_on ? c.tex_loc - VARYING_SLOT_VAR0 : 0; info->frag_tex_kind = c.tex_on ? c.tex_kind : 0;
      info->frag_tex_reg1 = c.tex_on ? c.tex_reg1 : 0; info->frag_smp_reg1 = c.tex_on ? c.smp_reg1 : 0;
      for (unsigned k = 0; k < c.nslots; k++) {
         info->frag_slot_loc[k] = c.slot_loc[k] - VARYING_SLOT_VAR0;
         info->frag_slot_comp[k] = c.slot_comp[k];
         info->frag_slot_mode[k] = c.slot_mode[k] == 3 ? 0 : c.slot_mode[k];
         info->frag_slot_cf[k] = c.slot_cf[k];
      }
      info->frag_nouts = c.nlstcol;
      info->frag_blend_tile = c.blend_tile;
      info->frag_ms_loop = c.msl;
      info->frag_blend_const = c.blend_const;
      info->frag_ncodes = c.nucode;
      for (unsigned k = 0; k < c.nucode && k < 4; k++)
         info->frag_pack_codes[k] = c.ucode[k];
      info->frag_nucons = c.nucons;
      for (unsigned k = 0; k < c.nucons; k++)
         info->frag_ucons[k] = c.ucons[k];
   }
   return true;
}

const char *agx3_rtf_name(unsigned f);

/* MSAA4 S1 (S1SAMPID), moved here by MSAA5-DECODE: at sample count 1 the only sample is sample 0 (D3D11: SV_SampleIndex = 0 on a single-sample target), so load_sample_id is the constant 0.
 * Done at the key, where agx3_opts.ms is the pipeline's sample count (the fragment front end runs before the key is known and saw ms = 0 for every pipeline). */
static bool s1_lower_sample_id_1x(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)data;
   if (in->intrinsic != nir_intrinsic_load_sample_id)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_imm_int(b, 0));
   return true;
}

static bool agx3_compile_shader_key_inner(nir_shader *nir, const struct agx3_pipeline_key *key, struct agx3_func *out, struct agx3_shader_info *info, char *err, size_t errsz);

/* MSAAFIX3 (AGX3_PK_A2C): alpha to coverage of a single-sample pipeline is D3D's alpha test at 0.5 on SV_Target0.a (covered where a >= 0.5): demote_if(a < 0.5) right behind the store of
 * SV_Target0.a, which frag_discard compiles as the hardware-passed alpha-test frame.  Apple's own 1x form (r3_a2c_1x, Metal) is that frame with the arms of the select swapped (keep where a > 0.5:
 * D3D keeps a == 0.5).  A shader that does not write SV_Target0.a, or writes it inside control flow, is refused */
static bool a2c_lower(nir_shader *nir, unsigned ms, char *err, size_t errsz)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_intrinsic_instr *st = NULL;
   nir_foreach_block(block, impl)
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_store_output)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         nir_io_semantics sem = nir_intrinsic_io_semantics(in);
         if (sem.location == FRAG_RESULT_DATA0 && !sem.dual_source_blend_index && nir_intrinsic_component(in) == 3 && in->src[0].ssa->num_components == 1) {
            if (block->cf_node.parent != &impl->cf_node) {     /* the demote must sit at the top level (frag_discard's frame) */
               snprintf(err, errsz, "unsupported: alpha to coverage with SV_Target0.a written inside control flow");
               return false;
            }
            st = in;
         }
      }
   if (!st) {
      snprintf(err, errsz, "unsupported: alpha to coverage of a pixel shader that writes no SV_Target0.a");
      return false;
   }
   nir_builder b = nir_builder_at(nir_after_instr(&st->instr));
   nir_def *a = st->src[0].ssa;
   /* the NIR here has 32-bit booleans (the form frag_discard reads: flt32 with the cutoff as a constant source) */
   nir_def *kill = nir_src_is_const(st->src[0]) ? nir_imm_int(&b, nir_src_as_float(st->src[0]) < 0.5f ? -1 : 0) : nir_build_alu2(&b, nir_op_flt32, a, nir_imm_float(&b, 0.5f));
   nir_demote_if(&b, kill);
   g_a2c_kill = g_a2c_alpha = NULL;
   if (ms) {
      if (nir_src_is_const(st->src[0])) {
         snprintf(err, errsz, "unsupported: alpha to coverage of a constant alpha at %u samples", ms);
         return false;
      }
      g_a2c_kill = kill;      /* frag_discard compiles this demote as the multisample coverage frame of the alpha */
      g_a2c_alpha = a;
   }
   nir_progress(true, impl, nir_metadata_none);
   return true;
}

/* MSAAFIX3 (AGX3_PK_SMASK): the SV_Coverage output must be one constant: it is ANDed into *m (the frame's mask); a value from a register has no decoded form */
static bool smask_scan(nir_shader *nir, unsigned *m, bool *wr, char *err, size_t errsz)
{
   nir_foreach_function_impl(impl, nir)
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_store_output)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (nir_intrinsic_io_semantics(in).location != FRAG_RESULT_SAMPLE_MASK)
               continue;
            if (!nir_src_is_const(in->src[0])) {
               snprintf(err, errsz, "unsupported: an SV_Coverage output that is not a constant (Apple's frame of r3_ms4_smask is decoded for a constant mask only)");
               return false;
            }
            *m &= (unsigned)nir_src_as_uint(in->src[0]);
            *wr = true;
         }
   return true;
}

bool agx3_compile_shader_key(nir_shader *nir, const struct agx3_pipeline_key *key, struct agx3_func *out, struct agx3_shader_info *info, char *err, size_t errsz)
{
   unsigned smask = 0;
   if (nir->info.stage == MESA_SHADER_FRAGMENT && (key->flags & AGX3_PK_A2C) && !a2c_lower(nir, AGX3_PK_SAMPLES(key->flags), err, errsz))
      return false;
   if (nir->info.stage == MESA_SHADER_FRAGMENT && (key->flags & (AGX3_PK_SMASK | AGX3_PK_SMASK_OUT))) {
      unsigned m = AGX3_PK_SMASK_BITS(key->flags);
      bool wr = false;
      if (!smask_scan(nir, &m, &wr, err, errsz))
         return false;
      if ((key->flags & AGX3_PK_SMASK) || wr)
         smask = 0x100u | m;
   }
   const unsigned savedsm = agx3_opts.smask, savedms = agx3_opts.ms;
   agx3_opts.smask = smask;
   agx3_opts.ms = nir->info.stage == MESA_SHADER_FRAGMENT ? AGX3_PK_SAMPLES(key->flags) : 0;      /* MSCOLOR */
   if (agx3_opts.ms != 0 && agx3_opts.ms != 2 && agx3_opts.ms != 4 && agx3_opts.ms != 8) {
      snprintf(err, errsz, "unsupported: sample count %u in the pipeline key (2, 4 or 8)", agx3_opts.ms);
      agx3_opts.smask = savedsm;
      agx3_opts.ms = savedms;
      return false;
   }
   if (nir->info.stage == MESA_SHADER_FRAGMENT && (agx3_opts.gg_mask & AGX3_GG_S1SAMPID) && !agx3_opts.ms)
      nir_shader_intrinsics_pass(nir, s1_lower_sample_id_1x, nir_metadata_control_flow, NULL);
   const bool okk = agx3_compile_shader_key_inner(nir, key, out, info, err, errsz);
   g_a2c_kill = g_a2c_alpha = NULL;
   agx3_opts.smask = savedsm;
   agx3_opts.ms = savedms;
   return okk;
}

static bool agx3_compile_shader_key_inner(nir_shader *nir, const struct agx3_pipeline_key *key, struct agx3_func *out, struct agx3_shader_info *info, char *err, size_t errsz)
{
   const char *saved = agx3_opts.rt_format, *savedt[AGX3_MAX_RT] = {0};
   bool mixed = false, savedm = agx3_opts.rt_mixed, mrtb = false, savedmb = agx3_opts.mrt_blend;
   struct agx3_blend savedbt[AGX3_MAX_RT];
   struct agx3_pipeline_key kint;
   memcpy(savedbt, agx3_opts.blend_t, sizeof savedbt);
   if (nir->info.stage == MESA_SHADER_FRAGMENT && (agx3_opts.gg_mask & AGX3_GG_INTRT)) {
      /* INTRT: an integer target does not blend (D3D ignores its blend state; Metal refuses it): the key's blending of such a target is dropped, its write mask stays */
      bool anyint = false;
      for (unsigned t = 0; t < AGX3_MAX_RT; t++) {
         const struct agx3_rtfmt *tf = key->rt_format[t] == AGX3_RTF_NONE || !agx3_rtf_name(key->rt_format[t]) ? NULL : agx3_rtfmt_find(agx3_rtf_name(key->rt_format[t]));
         if (tf && tf->pack == AGX3_PK_INT && (t ? key->blend_t[t].enable : key->blend.enable)) {
            if (!anyint)
               kint = *key;
            anyint = true;
            if (t)
               kint.blend_t[t].enable = false;
            else
               kint.blend.enable = false;
         }
      }
      if (anyint)
         key = &kint;
   }
   unsigned nbound = 0;      /* PSGAP: the number of bound render targets of the key (highest bound index + 1) */
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      const char *n = agx3_rtf_name(key->rt_format[0]);
      unsigned lastt = 0;
      for (unsigned t = 0; t < AGX3_MAX_RT; t++)
         if (key->rt_format[t] != AGX3_RTF_NONE)
            lastt = t + 1;
      mixed = false;
      nbound = lastt;
      /* GG3B: blending / a partial write mask of any target of a several-target compile.  Target 0 alone keeps the single-target paths; targets >= 1 need AGX3_PK_MIXED_RT (the MRT bit) */
      bool anybm = false, hibm = false;
      for (unsigned t = 0; t < AGX3_MAX_RT; t++) {
         const struct agx3_blend *b = t ? &key->blend_t[t] : &key->blend;
         if (b->enable || (b->write_mask & 0xf && (b->write_mask & 0xf) != 0xf)) {
            if (t || lastt > 1)
               anybm = true;
            if (t)
               hibm = true;
         }
      }
      if (hibm && !(key->flags & AGX3_PK_MIXED_RT)) {
         snprintf(err, errsz, "unsupported: blending or a colour write mask of a render target other than 0 (AGX3_PK_MIXED_RT is the several-target blend form)");
         return false;
      }
      if (anybm && (key->flags & AGX3_PK_MIXED_RT) && key->rt_format[0] == AGX3_RTF_A8_UNORM) {
         snprintf(err, errsz, "unsupported: blending or a colour write mask of several render targets together with an A8_UNORM target 0");
         return false;
      }
      mrtb = anybm && (key->flags & AGX3_PK_MIXED_RT);
      for (unsigned t = 0; t < lastt; t++)
         if (key->rt_format[t] != key->rt_format[0]) {
            /* GG3R R.2: another format than target 0, a gap below the last target or an unbound target 0: the mixed epilogue */
            if (!(key->flags & AGX3_PK_MIXED_RT)) {
               snprintf(err, errsz, "unsupported: render target %u has another format than target 0 (the several-target epilogues have one format: tile offset 4 t; AGX3_PK_MIXED_RT is the mixed form)", t);
               return false;
            }
            mixed = true;
         }
      mixed |= mrtb;
      if (!mixed && lastt > 1 && (key->flags & AGX3_PK_MIXED_RT)) {
         /* G3FA I8 (g3_f16x8: 8 x rgba16f, oracle mrt8f): equal targets of a format that is not the 4-byte four-component class take the mixed epilogue, whose tile offsets follow the format size (8 B per rgba16f target) */
         const struct agx3_rtfmt *f0 = agx3_rtfmt_find(n);

         if (f0 && (f0->ncomp != 4 || f0->lstcol_id != 13971 || f0->pack != AGX3_PK_PAIRS))
            mixed = true;
      }
      if (mixed) {
         for (unsigned t = 0; t < AGX3_MAX_RT; t++) {
            const char *tn = key->rt_format[t] == AGX3_RTF_NONE ? NULL : agx3_rtf_name(key->rt_format[t]);
            if (key->rt_format[t] != AGX3_RTF_NONE && !tn) {
               snprintf(err, errsz, "unsupported: render target %u: format %u in the pipeline key (formats with a captured epilogue: %s)", t, (unsigned)key->rt_format[t], agx3_rtfmt_list());
               return false;
            }
            savedt[t] = agx3_opts.rt_fmt_t[t];
            agx3_opts.rt_fmt_t[t] = tn;
            if (tn && !n)
               n = tn;
         }
      }
      if (!n) {
         snprintf(err, errsz, "unsupported: render target format %u in the pipeline key (formats with a captured epilogue: %s)", (unsigned)key->rt_format[0], agx3_rtfmt_list());
         return false;
      }
      agx3_opts.rt_format = n;
   }
   bool saveda = agx3_opts.rt_alpha;
   agx3_opts.rt_nbound = nbound;
   agx3_opts.rt_mixed = mixed;
   agx3_opts.mrt_blend = mrtb;
   if (mrtb)
      memcpy(agx3_opts.blend_t, key->blend_t, sizeof key->blend_t);
   agx3_opts.rt_alpha = nir->info.stage == MESA_SHADER_FRAGMENT && key->rt_format[0] == AGX3_RTF_A8_UNORM;
   bool savedz = agx3_opts.no_depth_out;
   agx3_opts.no_depth_out = nir->info.stage == MESA_SHADER_FRAGMENT && (key->flags & AGX3_PK_NO_DEPTH_OUT);
   struct agx3_blend savedb = agx3_opts.blend;
   if (nir->info.stage == MESA_SHADER_FRAGMENT)
      agx3_opts.blend = key->blend;
   if (agx3_opts.rt_alpha) {
      /* A8: the single channel is alpha, so it blends with the alpha equation (the colour factors of the alpha equation name alpha: b_factor_raw maps them for channel 3, and channel 0
       * carries the same value here, see frag_epilogue); the D3D mask's alpha bit is the channel's bit */
      agx3_opts.blend.op = agx3_opts.blend.op_alpha;
      agx3_opts.blend.src = agx3_opts.blend.src_alpha;
      agx3_opts.blend.dst = agx3_opts.blend.dst_alpha;
      if (agx3_opts.blend.write_mask & 8)
         agx3_opts.blend.write_mask = 0xf;
   }
   bool ok = agx3_compile_shader(nir, out, info, err, errsz);
   agx3_opts.rt_alpha = saveda;
   agx3_opts.rt_mixed = savedm;
   agx3_opts.mrt_blend = savedmb;
   memcpy(agx3_opts.blend_t, savedbt, sizeof savedbt);
   if (mixed)
      for (unsigned t = 0; t < AGX3_MAX_RT; t++)
         agx3_opts.rt_fmt_t[t] = savedt[t];
   agx3_opts.no_depth_out = savedz;
   agx3_opts.blend = savedb;
   agx3_opts.rt_format = saved;
   return ok;
}
