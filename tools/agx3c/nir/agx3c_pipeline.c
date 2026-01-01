// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S0: compiler options and the stage-1 NIR pipeline (design 4.1), pure NIR passes only.
 *
 * Not in S0 (needs the back-end IR): agx3_nir_lower_address, agx3_nir_lower_break. Their
 * input shape is whatever this pipeline leaves behind. */
#include <stdio.h>
#include <stdlib.h>
#include "nir.h"
#include "nir_builder.h"
#include "agx3c_kernels.h"
#include "agx3_ir.h"
#include "agx3_binding.h"

const nir_shader_compiler_options agx3c_nir_options = {
   .lower_fdiv = true,
   .lower_ffract = true,
   .lower_fsat = true,
   .lower_flrp32 = true,
   .lower_fpow = true,
   .lower_fmod = true,
   .lower_bitfield_extract = true,
   .lower_bitfield_insert = true,
   .lower_bitfield_reverse = true,
   .lower_bit_count = true,
   .lower_find_lsb = true,
   .lower_ifind_msb = true,
   .lower_ufind_msb = true,
   .lower_mul_high = true,
   .lower_isign = true,
   .lower_fsign = true,
   .lower_scmp = true,
   .lower_pack_half_2x16 = true,
   .lower_pack_unorm_2x16 = true,
   .lower_pack_snorm_2x16 = true,
   .lower_pack_unorm_4x8 = true,
   .lower_pack_snorm_4x8 = true,
   .lower_unpack_half_2x16 = true,
   .lower_unpack_unorm_2x16 = true,
   .lower_unpack_snorm_2x16 = true,
   .lower_unpack_unorm_4x8 = true,
   .lower_unpack_snorm_4x8 = true,
   .lower_extract_byte = true,
   .lower_extract_word = true,
   .lower_insert_byte = true,
   .lower_insert_word = true,
   .float_mul_add32 = nir_float_muladd_support_has_ffma | nir_float_muladd_support_fuse,
   .lower_int64_options = ~0,
   .lower_doubles_options = ~0,
   .support_16bit_alu = false,
   .max_unroll_iterations = 0,
};

/* coverage pass: 32-bit integer min / max / abs as compare + select.  The hardware forms that are proven are the two-instruction ones the back end already emits for ilt32 / ult32 + b32csel
 * (kernels of the table: isel_cmp 12297 and isel 12290); op12300 (the fused form of the corpus) has hw_proven = 0.  Runs after the optimisation loop, which would fold a bcsel(ilt) back. */
static bool lower_int_minmax_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   (void)data;
   nir_op cmp;
   bool swap;
   if (alu->op == nir_op_iabs && alu->def.bit_size == 32 && alu->def.num_components == 1) {      /* |x| = x < 0 ? -x : x (INT_MIN stays INT_MIN, as the hardware abs does) */
      b->cursor = nir_before_instr(&alu->instr);
      nir_def *x = nir_ssa_for_alu_src(b, alu, 0);
      nir_def *neg = nir_build_alu2(b, nir_op_ilt32, x, nir_imm_int(b, 0));
      nir_def_replace(&alu->def, nir_build_alu3(b, nir_op_b32csel, neg, nir_build_alu1(b, nir_op_ineg, x), x));
      return true;
   }
   switch (alu->op) {
   case nir_op_imin: cmp = nir_op_ilt32; swap = false; break;
   case nir_op_imax: cmp = nir_op_ilt32; swap = true; break;
   case nir_op_umin: cmp = nir_op_ult32; swap = false; break;
   case nir_op_umax: cmp = nir_op_ult32; swap = true; break;
   default: return false;
   }
   if (alu->def.bit_size != 32 || alu->def.num_components != 1)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x = nir_ssa_for_alu_src(b, alu, 0), *y = nir_ssa_for_alu_src(b, alu, 1);
   nir_def *lt = nir_build_alu2(b, cmp, x, y);
   nir_def *r = nir_build_alu3(b, nir_op_b32csel, lt, swap ? y : x, swap ? x : y);
   nir_def_replace(&alu->def, r);
   return true;
}
static bool agx3c_lower_int_minmax(nir_shader *shader)
{
   return nir_shader_alu_pass(shader, lower_int_minmax_instr, nir_metadata_control_flow, NULL);
}

/* section 14 (performance): a * b + c -> ffma (op2212, hardware-proven) when neither the fmul nor the fadd is `precise` (no_contract) and every use of the fmul is an fadd: the rule
 * of nir_opt_algebraic_late (is_only_used_by_fadd), which this pipeline does not run as a whole. Apple's compiler fuses these (fast math); D3D allows it for non-precise arithmetic. */
static bool only_fadd_uses(nir_def *d)
{
   nir_foreach_use_including_if(u, d) {
      if (nir_src_is_if(u))
         return false;
      nir_instr *p = nir_src_use_instr(u);
      if (p->type != nir_instr_type_alu || nir_instr_as_alu(p)->op != nir_op_fadd)
         return false;
   }
   return true;
}
static bool fuse_ffma_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   (void)data;
   if (alu->op != nir_op_fadd || alu->def.bit_size != 32 || alu->def.num_components != 1 || nir_alu_instr_no_contract(alu))
      return false;
   for (unsigned k = 0; k < 2; k++) {
      nir_def *m = alu->src[k].src.ssa;
      if (nir_def_instr(m)->type != nir_instr_type_alu)
         continue;
      nir_alu_instr *mul = nir_instr_as_alu(nir_def_instr(m));
      if (mul->op != nir_op_fmul || mul->def.bit_size != 32 || nir_alu_instr_no_contract(mul) || !only_fadd_uses(m))
         continue;
      b->cursor = nir_before_instr(&alu->instr);
      nir_def *r = nir_ffma(b, nir_ssa_for_alu_src(b, mul, 0), nir_ssa_for_alu_src(b, mul, 1), nir_ssa_for_alu_src(b, alu, 1 - k));
      nir_def_replace(&alu->def, r);
      return true;
   }
   return false;
}
static bool agx3c_fuse_ffma(nir_shader *shader)
{
   return nir_shader_alu_pass(shader, fuse_ffma_instr, nir_metadata_control_flow, NULL);
}

bool agx3c_lower_idiv(nir_shader *shader);        /* S5: nir/agx3c_lower_idiv.c */
bool agx3c_fix_bool_consts(nir_shader *shader);   /* S5: nir/agx3c_fix_bool_consts.c */

#if defined(_MSC_VER)
#define AGX3_TLS __declspec(thread)
#else
#define AGX3_TLS __thread
#endif
static AGX3_TLS bool g_ok;
static AGX3_TLS bool g_verbose;

static void step(nir_shader *nir, const char *name, bool progress)
{
   if (g_verbose)
      fprintf(stderr, "  [%s] %s %s\n", nir->info.name, name, progress ? "(changed)" : "");
   nir_validate_shader(nir, name);
}

#define RUN(nir, pass, ...)                                                   \
   do {                                                                       \
      bool _p = pass(nir, ##__VA_ARGS__);                                     \
      step(nir, #pass, _p);                                                   \
   } while (0)

static bool opt_loop(nir_shader *nir)
{
   bool any = false, progress;
   unsigned rounds = 0;
   do {
      progress = false;
      progress |= nir_opt_copy_prop(nir);
      progress |= nir_opt_dce(nir);
      progress |= nir_opt_dead_cf(nir);
      progress |= nir_opt_cse(nir);
      progress |= nir_opt_algebraic(nir);
      progress |= nir_opt_constant_folding(nir);
      progress |= nir_opt_if(nir, 0);
      if (!getenv("AGX3C_NO_BOOLFIX"))           /* the switch only exists so that a test can show the abort the pass prevents */
         progress |= agx3c_fix_bool_consts(nir);   /* nir_opt_if writes 1-bit constants into 32-bit boolean positions (S5, see the file) */
      progress |= nir_opt_remove_phis(nir);
      nir_validate_shader(nir, "opt_loop");
      any |= progress;
   } while (progress && ++rounds < 32);
   step(nir, "opt_loop", any);
   return rounds < 32;
}

/* section 16: adjacent 32-bit threadgroup loads -> one vec2 / vec4 load (Apple's op13249 / op13273: one instruction where we issued 2 / 4 op13237); vec3 and stores stay scalar (no tuple
 * class of 3 registers, no fitted vector store form). The forms address in 32-bit elements with a byte offset: 4-byte alignment is enough (gpudb rows with offsets #0x28 / #0x4c). */
static bool tg_vec_cb(unsigned align_mul, unsigned align_offset, unsigned bit_size, unsigned num_components, int64_t hole_size, nir_intrinsic_instr *low, nir_intrinsic_instr *high, void *data)
{
   (void)data; (void)high;
   return low->intrinsic == nir_intrinsic_load_shared && bit_size == 32 && (num_components == 2 || num_components == 4) && hole_size == 0 && align_mul >= 4 && align_offset % 4 == 0;
}

/* P9HANG round 21a: Buffer<T>.Load (txf of a texel buffer) is a Load of a 2-D view of the buffer, AGX3_TEXBUF_WIDTH texels a row: x = i & (W - 1), y = i >> log2 W (Apple's form,
 * oracle o_buf / t21a_tb: op465 mask + op17219 shift, then the 2-D Load op16349 / op16445; the UMD builds the matching linear texture state for a buffer SRV, agx_gen1 texbuf).  Apple also
 * clamps the index against the element count (op12300 with a driver word); not here: an index past the view reads past it (D3D: 0), UNPROVEN, no caller seen doing it */
static bool texbuf_instr(nir_builder *b, nir_instr *instr, void *data)
{
   (void)data;
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *t = nir_instr_as_tex(instr);
   if (t->sampler_dim != GLSL_SAMPLER_DIM_BUF || t->op != nir_texop_txf)
      return false;
   int ci = nir_tex_instr_src_index(t, nir_tex_src_coord);
   if (ci < 0)
      return false;
   b->cursor = nir_before_instr(instr);
   nir_def *x = nir_channel(b, t->src[ci].src.ssa, 0);
   nir_def *c = nir_vec2(b, nir_iand_imm(b, x, AGX3_TEXBUF_WIDTH - 1u), nir_ushr_imm(b, x, AGX3_TEXBUF_WIDTH_LOG2));
   nir_src_rewrite(&t->src[ci].src, c);
   t->sampler_dim = GLSL_SAMPLER_DIM_2D;
   t->coord_components = 2;
   return true;
}

static bool agx3c_lower_texbuf(nir_shader *nir)
{
   return nir_shader_instructions_pass(nir, texbuf_instr, nir_metadata_control_flow, NULL);
}


/* TEXFORMS2 / TXFOFFS (TEXFORMS2-DECODE A): Metal's read() has no texel offset, Apple adds the offset to the integer coordinate; D3D11 does the same (offset first, then the bounds test:
 * the TEXFIX test of the pixel front end sees the sum and, being unsigned, takes a negative one as out of range).  txf / txf_ms with an offset source become txf(coord + offset); the array layer is not offset */
static bool txf_offset_instr(nir_builder *b, nir_instr *instr, void *data)
{
   (void)data;
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *t = nir_instr_as_tex(instr);
   if (t->op != nir_texop_txf && t->op != nir_texop_txf_ms)
      return false;
   int oi = nir_tex_instr_src_index(t, nir_tex_src_offset), ci = nir_tex_instr_src_index(t, nir_tex_src_coord);
   if (oi < 0 || ci < 0)
      return false;
   b->cursor = nir_before_instr(instr);
   nir_def *coord = t->src[ci].src.ssa, *off = t->src[oi].src.ssa;
   unsigned nc = coord->num_components, no = off->num_components < nc ? off->num_components : nc;
   nir_def *ch[4];
   for (unsigned k = 0; k < nc; k++)
      ch[k] = nir_channel(b, coord, k);
   for (unsigned k = 0; k < no; k++)
      ch[k] = nir_iadd(b, ch[k], nir_channel(b, off, k));
   nir_src_rewrite(&t->src[ci].src, nir_vec(b, ch, nc));
   nir_tex_instr_remove_src(t, oi);
   return true;
}

bool agx3c_lower_txf_offset(nir_shader *nir)   /* also called by the pixel front end (agx3c_frag.c) before its texture-fix lowering */
{
   return nir_shader_instructions_pass(nir, txf_offset_instr, nir_metadata_control_flow, NULL);
}

/* ALULINK: unpack_32_2x16 (HLSL f16tof32 / countbits-class sources reach the back end as a 16x2 vector) is only a pair of the split forms the back end already selects */
static bool unpack_32_2x16_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   (void)data;
   if (alu->op != nir_op_unpack_32_2x16)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x = nir_ssa_for_alu_src(b, alu, 0);
   nir_def_replace(&alu->def, nir_vec2(b, nir_unpack_32_2x16_split_x(b, x), nir_unpack_32_2x16_split_y(b, x)));
   return true;
}

/* ALULINK: the lowerings the compiler's NIR options ask for but the pipeline never ran: nir_lower_alu (bitfield_reverse, bit_count, mul_high) and the split of unpack_32_2x16, then the 1-bit
 * ieq / bcsel conditions the algebraic bitfield_extract / bitfield_insert / find_lsb / find_msb lowerings write inside the loop (after the bool lowering) are made 32-bit once more */
/* a half converted to a float / integer: HLSL f16tof32 arrives as f2f32 / f2u32 / f2i32 of one component of unpack_32_2x16(x), which the back end has no form for; unpack_half_2x16 (op1026) is it.  Runs after
 * the optimisation loop, whose algebraic rules would fold a rebuilt f2u32(f2f32(x)) back */
static bool f2i_half_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   (void)data;
   if ((alu->op != nir_op_f2f32 && alu->op != nir_op_f2u32 && alu->op != nir_op_f2i32) || nir_src_bit_size(alu->src[0].src) != 16)
      return false;
   nir_scalar sc = nir_scalar_chase_alu_src(nir_get_scalar(&alu->def, 0), 0);
   if (!nir_scalar_is_alu(sc) || nir_scalar_alu_op(sc) != nir_op_unpack_32_2x16)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x = nir_channel(b, nir_scalar_chase_alu_src(sc, 0).def, nir_scalar_chase_alu_src(sc, 0).comp);
   nir_def *f = nir_channel(b, nir_unpack_half_2x16(b, x), sc.comp);
   nir_def_replace(&alu->def, alu->op == nir_op_f2f32 ? f : alu->op == nir_op_f2u32 ? nir_f2u32(b, f) : nir_f2i32(b, f));
   return true;
}

static bool alulink_lower(nir_shader *nir)
{
   bool p = false;

   p |= nir_lower_alu(nir);
   if (p) {
      RUN(nir, nir_opt_dce);
      RUN(nir, nir_lower_alu_to_scalar, NULL, NULL);
   }
   return p;
}


/* LINKAGE2 (MINPREC, retired): D3D min-precision types (min16float / min16uint / min16int) computed at full precision.  dxilconv hands the pixel / vertex program i16 / f16 values the back end has no form for
 * (agx3_isel refuses every ALU source that is not 32-bit: `u2f32 with a 16-bit source`).  The D3D spec lets min precision run at 32 bits, so: 16-bit ALU ops are lowered to 32 (nir_lower_bit_size), 16-bit
 * input loads become 32-bit loads narrowed again, 16-bit output stores widen first, and a widening of a narrowing (u2u32(u2u16(x)), f2f32(f2f16(x)), i2f32(i2i16(x)) ...) is the value itself. */
int agx3c_minprec = 0;

static bool minprec_unpack_half_chain(const nir_alu_instr *alu)
{
   /* HLSL f16tof32: f2f32 / f2u32 / f2i32 of a component of unpack_32_2x16, rewritten to unpack_half_2x16 after the optimisation loop (f2i_half_instr) */
   if ((alu->op != nir_op_f2f32 && alu->op != nir_op_f2u32 && alu->op != nir_op_f2i32) || nir_src_bit_size(alu->src[0].src) != 16)
      return false;
   nir_scalar sc = nir_scalar_chase_alu_src(nir_get_scalar((nir_def *)&alu->def, 0), 0);
   return nir_scalar_is_alu(sc) && nir_scalar_alu_op(sc) == nir_op_unpack_32_2x16;
}

static unsigned minprec_bit_size_cb(const nir_instr *instr, void *data)
{
   (void)data;
   if (instr->type != nir_instr_type_alu)
      return 0;
   const nir_alu_instr *alu = nir_instr_as_alu(instr);
   const nir_op_info *oi = &nir_op_infos[alu->op];
   if (nir_alu_type_get_type_size(oi->output_type) == 16 || minprec_unpack_half_chain(alu))
      return 0;
   if (nir_op_is_vec_or_mov(alu->op))
      return 0;
   bool any16 = alu->def.bit_size == 16;
   for (unsigned i = 0; i < oi->num_inputs; i++)
      any16 |= nir_src_bit_size(alu->src[i].src) == 16;
   return any16 ? 32 : 0;
}

static bool minprec_narrow(nir_op op)
{
   return op == nir_op_u2u16 || op == nir_op_i2i16 || op == nir_op_f2f16 || op == nir_op_f2f16_rtz || op == nir_op_f2f16_rtne;
}

static bool minprec_fold_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   (void)data;
   const nir_op_info *oi = &nir_op_infos[alu->op];
   bool prog = false;
   for (unsigned i = 0; i < oi->num_inputs; i++) {
      nir_def *d = alu->src[i].src.ssa;
      if (nir_def_instr(d)->type != nir_instr_type_alu)
         continue;
      nir_alu_instr *n = nir_instr_as_alu(nir_def_instr(d));
      if (!minprec_narrow(n->op) || nir_src_bit_size(n->src[0].src) != 32 || n->def.num_components != 1)
         continue;
      if (alu->op == nir_op_u2u32 || alu->op == nir_op_i2i32 || alu->op == nir_op_f2f32) {
         bool same = (alu->op == nir_op_u2u32 && n->op == nir_op_u2u16) || (alu->op == nir_op_i2i32 && n->op == nir_op_i2i16) ||
                     (alu->op == nir_op_f2f32 && n->op != nir_op_u2u16 && n->op != nir_op_i2i16);
         if (!same)
            continue;
         b->cursor = nir_before_instr(&alu->instr);
         nir_def *v = nir_channel(b, n->src[0].src.ssa, n->src[0].swizzle[0]);
         nir_def_replace(&alu->def, v);
         return true;
      }
      if (alu->op == nir_op_u2f32 || alu->op == nir_op_i2f32 || alu->op == nir_op_f2u32 || alu->op == nir_op_f2i32) {
         bool ok = ((alu->op == nir_op_u2f32 && n->op == nir_op_u2u16) || (alu->op == nir_op_i2f32 && n->op == nir_op_i2i16) ||
                    ((alu->op == nir_op_f2u32 || alu->op == nir_op_f2i32) && n->op != nir_op_u2u16 && n->op != nir_op_i2i16));
         if (!ok)
            continue;
         nir_src_rewrite(&alu->src[i].src, n->src[0].src.ssa);
         alu->src[i].swizzle[0] = n->src[0].swizzle[0];
         prog = true;
      }
   }
   return prog;
}

static bool minprec_io_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)data;
   switch (in->intrinsic) {
   case nir_intrinsic_load_input:
   case nir_intrinsic_load_interpolated_input: {
      if (in->def.bit_size != 16)
         return false;
      nir_alu_type t = nir_intrinsic_dest_type(in);
      nir_alu_type base = nir_alu_type_get_base_type(t);
      if (base != nir_type_float && base != nir_type_uint && base != nir_type_int)
         return false;
      in->def.bit_size = 32;
      nir_intrinsic_set_dest_type(in, base | 32);
      b->cursor = nir_after_instr(&in->instr);
      nir_def *n = base == nir_type_float ? nir_f2f16(b, &in->def) : base == nir_type_uint ? nir_u2u16(b, &in->def) : nir_i2i16(b, &in->def);
      nir_def_rewrite_uses_after(&in->def, n);
      return true;
   }
   case nir_intrinsic_store_output: {
      if (nir_src_bit_size(in->src[0]) != 16)
         return false;
      nir_alu_type t = nir_intrinsic_src_type(in);
      nir_alu_type base = nir_alu_type_get_base_type(t);
      if (base != nir_type_float && base != nir_type_uint && base != nir_type_int)
         return false;
      b->cursor = nir_before_instr(&in->instr);
      nir_def *w = base == nir_type_float ? nir_f2f32(b, in->src[0].ssa) : base == nir_type_uint ? nir_u2u32(b, in->src[0].ssa) : nir_i2i32(b, in->src[0].ssa);
      nir_src_rewrite(&in->src[0], w);
      nir_intrinsic_set_src_type(in, base | 32);
      return true;
   }
   default:
      return false;
   }
}

static void minprec_lower(nir_shader *nir)
{
   nir_shader_intrinsics_pass(nir, minprec_io_instr, nir_metadata_control_flow, NULL);
   nir_lower_bit_size(nir, minprec_bit_size_cb, NULL);
   for (unsigned k = 0; k < 2; k++) {
      nir_opt_constant_folding(nir);
      nir_shader_alu_pass(nir, minprec_fold_instr, nir_metadata_control_flow, NULL);
      nir_opt_dce(nir);
   }
}

bool agx3c_run_pipeline(nir_shader *nir, bool verbose)
{
   g_verbose = verbose;
   g_ok = true;
   nir_validate_shader(nir, "input");

   /* control flow: returns and continues disappear before SSA construction, so that no phi
    * has to be repaired (design 4.1 step 2; the continue pass is ours) */
   RUN(nir, agx3c_lower_continue);
   RUN(nir, nir_lower_continue_constructs); /* drops the (now empty) continue constructs */
   RUN(nir, nir_lower_returns);             /* asserts that no continue construct is left */
   RUN(nir, nir_lower_vars_to_ssa);
   RUN(nir, agx3c_lower_texbuf);            /* round 21a: texel-buffer Loads as 2-D Loads */
   RUN(nir, agx3c_lower_txf_offset);        /* TEXFORMS2 TXFOFFS: Load with a texel offset = Load of coord + offset */
   RUN(nir, nir_opt_dce);

   /* scalarisation (D3: scalar ALU, scalar memory until stage 5) */
   RUN(nir, nir_lower_alu_to_scalar, NULL, NULL);
   RUN(nir, agx3c_lower_idiv);              /* S5: integer divide / modulo as an exact shift-subtract sequence (before the bool lowering) */
   RUN(nir, nir_lower_load_const_to_scalar);
   RUN(nir, nir_lower_phis_to_scalar, NULL, NULL);

   /* bools become 32-bit values in GPRs. NIR's representation of true is ~0u, not 1
    * (NIR_TRUE); the hardware compares produce 0/1. S1's isel must account for that. */
   if (nir->info.stage == MESA_SHADER_VERTEX) {
      /* INTEGRATION.md 015: the selects of the vertex stage (below) once more while the bools are 1-bit: a peephole_select after nir_lower_bool_to_int32 builds `bcsel` with a
       * 32-bit condition, which NIR's validator refuses (abort) -- the non-constant division's ifs (hlsl_umod_vs.hlsl) were the first vertex program that had them */
      nir_opt_peephole_select_options ps0 = {.limit = 24, .indirect_load_ok = false, .expensive_alu_ok = true, .discard_ok = false};
      RUN(nir, nir_opt_peephole_select, &ps0);
      RUN(nir, nir_opt_dce);
   }
   RUN(nir, nir_lower_bool_to_int32);
   alulink_lower(nir);      /* ALULINK (retired) */
   if (agx3c_minprec)
      minprec_lower(nir);

   if (!opt_loop(nir)) {
      fprintf(stderr, "%s: optimisation loop does not converge\n", nir->info.name);
      return false;
   }
   {
      RUN(nir, nir_shader_alu_pass, f2i_half_instr, nir_metadata_control_flow, NULL);
      RUN(nir, nir_opt_dce);
      RUN(nir, nir_shader_alu_pass, unpack_32_2x16_instr, nir_metadata_control_flow, NULL);
      RUN(nir, nir_lower_bool_to_int32);        /* the bools the loop's algebraic lowerings made (see alulink_lower) */
   }
   if (nir->info.stage == MESA_SHADER_COMPUTE && !getenv("AGX3C_TG_OLD") && !getenv("AGX3C_NO_TGVEC")) {
      nir_load_store_vectorize_options vo = {.callback = tg_vec_cb, .modes = nir_var_mem_shared};
      if (nir_opt_load_store_vectorize(nir, &vo)) {
         RUN(nir, nir_lower_alu_to_scalar, NULL, NULL);
         RUN(nir, nir_opt_copy_prop);
         RUN(nir, nir_opt_dce);
      }
   }
   if (nir->info.stage == MESA_SHADER_VERTEX) {
      /* capture session G (g_v_cflow): Apple compiles the conditionals of a vertex shader (if / else-if on an attribute, a constant 3-iteration loop) to selects, no push / pop at all.
       * Arms without side effects become b32csel here, so the fixed fetch / output templates never see a scope */
      nir_opt_peephole_select_options ps = {.limit = 24, .indirect_load_ok = false, .expensive_alu_ok = true, .discard_ok = false};
      RUN(nir, nir_opt_peephole_select, &ps);
      RUN(nir, nir_opt_dce);
      RUN(nir, nir_opt_constant_folding);
   }
   if (!getenv("AGX3C_NO_FFMA")) {
      RUN(nir, agx3c_fuse_ffma);
      RUN(nir, nir_opt_dce);
   }
   RUN(nir, nir_lower_load_const_to_scalar);
   RUN(nir, agx3c_lower_int_minmax);
   RUN(nir, nir_opt_dce);
   nir_divergence_analysis(nir);
   nir_validate_shader(nir, "final");
   return g_ok;
}
