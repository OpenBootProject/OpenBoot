// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* s1a: `agx3c fragment FILE.spv --rt-format F --name X --out DIR [--frag-consts uniform|ldimm] [--ra-policy ...] [--print]`
 *
 * GLSL fragment shader (compiled to SPIR-V by glslangValidator, tools/agx3c/frag/) -> spirv_to_nir (MESA_SHADER_FRAGMENT) -> I/O lowering -> the stage-1 NIR pipeline ->
 * the back end in fragment mode (agx3_isel.c "s1a") -> X.fs.agx3s (listing) + X.fs.info.json (what the Python driver needs: slots, outputs, registers).
 * Refusals are `error: unsupported: ...` lines with exit status 1 (vertex shaders, texture, depth output, discard cite E21.1). See docs/FRAGMENT.md. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "nir.h"
#include "nir_builder.h"
#include "nir_spirv.h"
#include "agx3_ir.h"
#include "agx3c_kernels.h"
bool agx3c_lower_typed_buf_ps(nir_shader *s, const unsigned *fmt, bool oit, char *err, size_t errsz);   /* nir/agx3c_lower_typed_buf.c (PSTBUF) */

nir_shader *agx3c_frag_spirv_to_nir_mem(const uint32_t *words, size_t nwords, char *err, size_t errsz);
nir_shader *agx3c_frag_spirv_to_nir_cbuf(const uint32_t *words, size_t nwords, char *err, size_t errsz, uint32_t *cdata, unsigned cap, unsigned *cwords, unsigned *cslot);
nir_shader *agx3c_vert_spirv_to_nir_mem(const uint32_t *words, size_t nwords, char *err, size_t errsz);

static unsigned type_size_vec4(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

/* single-sample render targets only: the sample position is the pixel centre */
static bool lower_center(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_sample_pos_or_center)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_imm_vec2(b, 0.5f, 0.5f));
   return true;
}

/* INTEGRATION.md 015: `if (c) { discard; }` at the top level (what dxil-spirv gives for HLSL `if (x) discard;`) -> demote_if(c) / terminate_if(c) in front of the if: the form the
 * discard frame of agx3_isel.c takes.  Anything else stays as it is (and is refused by frag_scan / isel). */
static bool lower_cond_discard(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool progress = false;
   foreach_list_typed_safe(nir_cf_node, node, node, &impl->body) {
      if (node->type != nir_cf_node_if)
         continue;
      nir_if *nif = nir_cf_node_as_if(node);
      if (!exec_list_is_singular(&nif->then_list) || !exec_list_is_singular(&nif->else_list))
         continue;
      nir_block *tb = nir_if_first_then_block(nif), *eb = nir_if_first_else_block(nif);
      if (!exec_list_is_empty(&eb->instr_list) || exec_list_is_empty(&tb->instr_list))
         continue;
      nir_intrinsic_instr *d = NULL;
      bool other = false;
      nir_foreach_instr(instr, tb) {
         if (instr->type == nir_instr_type_intrinsic && (nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_demote || nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_terminate) && !d)
            d = nir_instr_as_intrinsic(instr);
         else
            other = true;
      }
      if (!d || other)
         continue;
      nir_builder b = nir_builder_at(nir_before_cf_node(node));
      if (d->intrinsic == nir_intrinsic_demote)
         nir_demote_if(&b, nif->condition.ssa);
      else
         nir_terminate_if(&b, nif->condition.ssa);
      nir_cf_node_remove(node);
      progress = true;
   }
   if (progress)
      nir_progress(true, impl, nir_metadata_none);
   return progress;
}

/* CAPTURE-G-COMPILER 19: discard anywhere (inside ifs / loops, several discards, an unconditional one): Apple if-converts it (oracle ps_discard_if / ps_discard_cb: the conditions are combined
 * into the coverage half of ONE discard frame at the top level).  Here: a boolean local `kill` (false at the start), every discard site ORs its condition into it and goes away, and one
 * demote_if(kill) closes the shader (after the outputs: the frame then sits in front of the colour stores, as in Apple's programs).  The pixel keeps running to the end; outputs of a killed
 * pixel are dropped by the frame, and a pixel shader has no memory side effects here (frag_scan refuses buffers).  A shader whose only discard is one conditional discard at the top level
 * keeps its old code (the hardware-passed alpha-test frame of discard_alpha). */
static bool is_discard(nir_intrinsic_instr *in)
{
   return in->intrinsic == nir_intrinsic_demote || in->intrinsic == nir_intrinsic_terminate || in->intrinsic == nir_intrinsic_demote_if || in->intrinsic == nir_intrinsic_terminate_if;
}
static bool lower_discard_general(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   unsigned n = 0;
   bool simple = true;
   nir_foreach_block(block, impl)
      nir_foreach_instr(instr, block)
         if (instr->type == nir_instr_type_intrinsic && is_discard(nir_instr_as_intrinsic(instr))) {
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            n++;
            if (block->cf_node.parent != &impl->cf_node || in->intrinsic == nir_intrinsic_demote || in->intrinsic == nir_intrinsic_terminate)
               simple = false;
         }
   if (!n || (n == 1 && simple))
      return false;
   nir_variable *kill = nir_local_variable_create(impl, glsl_bool_type(), "agx3_kill");
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_store_var(&b, kill, nir_imm_false(&b), 1);
   nir_foreach_block(block, impl)
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic || !is_discard(nir_instr_as_intrinsic(instr)))
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         b.cursor = nir_before_instr(instr);
         nir_def *cond = (in->intrinsic == nir_intrinsic_demote_if || in->intrinsic == nir_intrinsic_terminate_if) ? in->src[0].ssa : nir_imm_true(&b);
         nir_store_var(&b, kill, nir_ior(&b, nir_load_var(&b, kill), cond), 1);
         nir_instr_remove(instr);
      }
   b.cursor = nir_after_impl(impl);
   nir_demote_if(&b, nir_load_var(&b, kill));
   nir_progress(true, impl, nir_metadata_none);
   nir_lower_vars_to_ssa(nir);
   nir_opt_constant_folding(nir);
   nir_opt_dce(nir);
   return true;
}


/* ---- TEXOPS (AGX3_GG_TEXOPS, TEXOPS.md): size queries and gather4_po of a pixel shader ----
 * GetDimensions (txs / query_levels / texture_samples) reads the 32-byte texture state the UMD wrote (agxumd_texdesc.c; agx3_desc.xml TexStateRead): width_m1 bits 28..42, height_m1 43..57,
 * sample_code 58..59, multi_level 60, depth_m1 110..123, first level 172..175, LAST level 176..183.  Apple's G17X compiler does the same in its preamble (oracle ./scratch/texops/orc/sq, q2d / q2a / q3d /
 * qms): words 0, 1 and 4, 5 of the state, width = funnel(w0, w1) >> 28 & 0x7fff, the first level only when multi_level is set, size = max(1, (m1 + 1) >> (first + lod)), levels = (last & 0xf) + 1 - first,
 * samples = 2 << sample_code (types 0x24 / 0x28; 1 otherwise).  Here the words are `load_ubo` of block AGX3_PS_TSTATE_UBO (offset 32 * t + 4 * word), which the back end turns into the device load U0/8 + offset.
 * gather4_po (a register offset, SM5): coord += offset (6-bit signed) / size of the view's level 0; the gather then has no offset. */
extern bool agx3c_lower_txf_offset(nir_shader *nir);
static unsigned ts_blk = AGX3_PS_TSTATE_UBO;      /* PSIMGSZ: the block of the state words ts_size reads (the texture-state array, or the read states of the RW textures) */
static nir_def *ts_word(nir_builder *b, unsigned t, unsigned w)
{
   return nir_load_ubo(b, 1, 32, nir_imm_int(b, ts_blk), nir_imm_int(b, 32 * t + 4 * w), .align_mul = 4, .align_offset = 0, .range_base = 0, .range = ~0u);
}
static bool ts_binding(nir_tex_instr *tex, unsigned *t)
{
   int k = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   nir_deref_instr *d = k < 0 ? NULL : nir_src_as_deref(tex->src[k].src);
   if (!d || d->deref_type != nir_deref_type_var || d->var->data.binding >= 128)
      return false;
   *t = d->var->data.binding;
   {
      /* TEXFORMS2 / TSDENSE (TEXFORMS2-DECODE F): the pixel texture-state array is DENSE (BINDLIM: element k = the k-th declared texture register, the UMD gathers by bl_tex_reg, every sample's #tidx is the dense
       * index), so the state words of t<reg> sit at its rank among the declared textures of set 0, the same enumeration as bindlim_scan (declared, not still used) */
      nir_shader *sh = nir_cf_node_get_function(&tex->instr.block->cf_node)->function->shader;
      unsigned k = 0;
      nir_foreach_variable_with_modes(var, sh, nir_var_uniform) {
         const struct glsl_type *ty = glsl_without_array(var->type);
         if (var->data.descriptor_set == 0 && !glsl_type_is_bare_sampler(ty) && glsl_type_is_texture(ty) && var->data.binding < 128 && var->data.binding < d->var->data.binding)
            k++;
      }
      *t = k;
   }
   return true;
}
static nir_def *ts_size(nir_builder *b, unsigned t, nir_def *lod, enum glsl_sampler_dim dim, bool arr, unsigned ncomp)
{
   nir_def *w0 = ts_word(b, t, 0), *w1 = ts_word(b, t, 1), *w3 = ts_word(b, t, 3), *w5 = ts_word(b, t, 5), *one = nir_imm_int(b, 1), *c[4];
   nir_def *first = nir_bcsel(b, nir_ine_imm(b, nir_iand_imm(b, w1, 1u << 28), 0), nir_iand_imm(b, nir_ushr_imm(b, w5, 12), 0xf), nir_imm_int(b, 0));
   nir_def *l = lod ? nir_iadd(b, first, lod) : first;
   nir_def *depth = nir_iadd_imm(b, nir_iand_imm(b, nir_ushr_imm(b, w3, 14), 0x3fff), 1);
   unsigned n = 0;
   c[n++] = nir_umax(b, nir_ushr(b, nir_iadd_imm(b, nir_ior(b, nir_ushr_imm(b, w0, 28), nir_ishl_imm(b, nir_iand_imm(b, w1, 0x7ff), 4)), 1), l), one);
   if (dim != GLSL_SAMPLER_DIM_1D)
      c[n++] = nir_umax(b, nir_ushr(b, nir_iadd_imm(b, nir_iand_imm(b, nir_ushr_imm(b, w1, 11), 0x7fff), 1), l), one);
   if (dim == GLSL_SAMPLER_DIM_3D)
      c[n++] = nir_umax(b, nir_ushr(b, depth, l), one);
   if (arr)       /* layers; a cube array has 6 per element (x / 6 = umulhi(x, 0xaaaaaaab) >> 2) */
      c[n++] = dim == GLSL_SAMPLER_DIM_CUBE ? nir_ushr_imm(b, nir_umul_high(b, depth, nir_imm_int(b, (int)0xaaaaaaabu)), 2) : depth;
   while (n < ncomp)
      c[n++] = one;
   return nir_vec(b, c, ncomp);
}
static bool lower_texops_instr(nir_builder *b, nir_instr *instr, void *data)
{
   (void)data;
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   unsigned t;
   if (tex->sampler_dim == GLSL_SAMPLER_DIM_BUF || tex->sampler_dim == GLSL_SAMPLER_DIM_RECT || !ts_binding(tex, &t))     /* a typed buffer SRV has no texture state */
      return false;
   b->cursor = nir_before_instr(instr);
   if (tex->op == nir_texop_tg4) {
      int k = nir_tex_instr_src_index(tex, nir_tex_src_offset), ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
      if (k < 0 || ci < 0 || nir_src_is_const(tex->src[k].src) || tex->sampler_dim != GLSL_SAMPLER_DIM_2D || nir_src_num_components(tex->src[k].src) != 2)
         return false;
      nir_def *off = nir_ishr_imm(b, nir_ishl_imm(b, tex->src[k].src.ssa, 26), 26);
      nir_def *d = nir_fmul(b, nir_i2f32(b, off), nir_frcp(b, nir_u2f32(b, ts_size(b, t, NULL, GLSL_SAMPLER_DIM_2D, false, 2))));
      nir_def *co = tex->src[ci].src.ssa, *v[3];
      for (unsigned q = 0; q < co->num_components && q < 3; q++)
         v[q] = q < 2 ? nir_fadd(b, nir_channel(b, co, q), nir_channel(b, d, q)) : nir_channel(b, co, q);
      nir_src_rewrite(&tex->src[ci].src, nir_vec(b, v, co->num_components));
      nir_tex_instr_remove_src(tex, k);
      return true;
   }
   nir_def *v;
   if (tex->op == nir_texop_txs) {
      int k = nir_tex_instr_src_index(tex, nir_tex_src_lod);
      v = ts_size(b, t, k < 0 ? NULL : tex->src[k].src.ssa, tex->sampler_dim == GLSL_SAMPLER_DIM_MS ? GLSL_SAMPLER_DIM_2D : tex->sampler_dim, tex->is_array, tex->def.num_components);
   } else if (tex->op == nir_texop_query_levels) {
      nir_def *w5 = ts_word(b, t, 5);
      v = nir_isub(b, nir_iadd_imm(b, nir_iand_imm(b, nir_ushr_imm(b, w5, 16), 0xf), 1), nir_iand_imm(b, nir_ushr_imm(b, w5, 12), 0xf));
   } else if (tex->op == nir_texop_texture_samples) {
      nir_def *w0 = ts_word(b, t, 0), *w1 = ts_word(b, t, 1);
      v = nir_bcsel(b, nir_ior(b, nir_ieq_imm(b, nir_iand_imm(b, w0, 0x3f), 0x24), nir_ieq_imm(b, nir_iand_imm(b, w0, 0x3f), 0x28)), nir_ishl(b, nir_imm_int(b, 2), nir_iand_imm(b, nir_ushr_imm(b, w1, 26), 3)), nir_imm_int(b, 1));
   } else
      return false;
   if (tex->def.bit_size != 32)
      return false;
   nir_def_rewrite_uses(&tex->def, v);
   nir_instr_remove(instr);
   return true;
}
/* ---- SMALLS (AGX3_GG_SMALLS with TEXOPS, SMALLS.md): GetSamplePosition of a Texture2DMS ----
 * dxil-spirv builds D3D's standard sample-position table (16 vec2 entries, entry N - 1 + i for N = 1 / 2 / 4 / 8 / 16 samples: the same table as D3D11's standard pattern) as a
 * constant local array and indexes it with `OpImageQuerySamples - 1 + index`.  The sample count is the TEXOPS texture-state read, so the index is dynamic: a dynamic load of a constant vec2
 * array becomes a select chain on the index (out of range selects the last entry). */
static bool lower_vec2_lut_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)data;
   if (in->intrinsic != nir_intrinsic_load_deref || in->def.bit_size != 32 || in->def.num_components != 2)
      return false;
   nir_deref_instr *d = nir_src_as_deref(in->src[0]);
   if (!d || d->deref_type != nir_deref_type_array)
      return false;
   const bool cidx = nir_src_is_const(d->arr.index);
   if (cidx && !(agx3_opts.gg_mask & AGX3_GG_SMPLUT))     /* MSAA5 G-B (SMPLUT): GetRenderTargetSamplePosition has a constant index (the spec constant folded) */
      return false;
   nir_deref_instr *p = nir_deref_instr_parent(d);
   if (!p || p->deref_type != nir_deref_type_var || !p->var->constant_initializer || (p->var->data.mode != nir_var_function_temp && p->var->data.mode != nir_var_shader_temp))
      return false;
   const struct glsl_type *t = p->var->type;
   if (!glsl_type_is_array(t) || !glsl_type_is_vector(glsl_get_array_element(t)) || glsl_get_vector_elements(glsl_get_array_element(t)) != 2 || glsl_get_bit_size(glsl_get_array_element(t)) != 32)
      return false;
   const unsigned n = glsl_get_length(t);
   const nir_constant *ci = p->var->constant_initializer;
   if (n == 0 || n > 32 || ci->num_elements != n || d->arr.index.ssa->bit_size != 32)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   if (cidx) {
      const unsigned k = MIN2(nir_src_as_uint(d->arr.index), n - 1);
      nir_def_replace(&in->def, nir_vec2(b, nir_imm_int(b, ci->elements[k]->values[0].u32), nir_imm_int(b, ci->elements[k]->values[1].u32)));
      return true;
   }
   nir_def *x = d->arr.index.ssa, *c[2];
   for (unsigned q = 0; q < 2; q++) {
      nir_def *acc = nir_imm_int(b, ci->elements[n - 1]->values[q].u32);
      for (int k = (int)n - 2; k >= 0; k--)
         acc = nir_bcsel(b, nir_ieq_imm(b, x, k), nir_imm_int(b, ci->elements[k]->values[q].u32), acc);
      c[q] = acc;
   }
   nir_def_replace(&in->def, nir_vec2(b, c[0], c[1]));
   return true;
}

/* ---- TEXFIX (AGX3_GG_TEXFIX with AGX3_GG_TEXOPS, TEXFIX.md): D3D's texel-fetch and array-layer rules from the texture state ----
 * Load (txf, not multisampled): a level >= the view's levels or a coordinate (layer) >= the level's size (unsigned: negatives too) reads 0 (D3D11 3.6.11 / the Wine test_texture rows at level 3 and
 * the BC level 1 rows).  Apple's compiler does not do it for Metal's read() (undefined there; oracle ps_ld only clamps the x coordinate with op12489), so this is our own select around the fetch.
 * Sample / Gather of a 2-D array (not a Load): layer = clamp(round_ne(z), 0, layers - 1) (D3D; the hardware conversion op10229 of a negative or too large layer is not specified).  A constant layer
 * is left as it is (the constant-layer form needs an immediate). */
static bool lower_texfix_instr(nir_builder *b, nir_instr *instr, void *data)
{
   (void)data;
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   unsigned t;
   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   if (ci < 0 || tex->is_shadow || !ts_binding(tex, &t) || (tex->sampler_dim != GLSL_SAMPLER_DIM_1D && tex->sampler_dim != GLSL_SAMPLER_DIM_2D && tex->sampler_dim != GLSL_SAMPLER_DIM_3D))
      return false;
   nir_def *co = tex->src[ci].src.ssa;
   const unsigned nco = co->num_components;
   if (tex->op == nir_texop_txf) {
      if (tex->def.bit_size != 32 || nco > 3)
         return false;
      const int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
      b->cursor = nir_before_instr(instr);
      nir_def *lod = li < 0 ? nir_imm_int(b, 0) : tex->src[li].src.ssa;
      nir_def *w5 = ts_word(b, t, 5);
      nir_def *levels = nir_isub(b, nir_iadd_imm(b, nir_iand_imm(b, nir_ushr_imm(b, w5, 16), 0xf), 1), nir_iand_imm(b, nir_ushr_imm(b, w5, 12), 0xf));
      nir_def *size = ts_size(b, t, lod, tex->sampler_dim, tex->is_array, nco);
      nir_def *oob = nir_uge(b, lod, levels);
      for (unsigned k = 0; k < nco; k++)
         oob = nir_ior(b, oob, nir_uge(b, nir_channel(b, co, k), nir_channel(b, size, k)));
      b->cursor = nir_after_instr(instr);
      nir_def *r = nir_bcsel(b, oob, nir_imm_zero(b, tex->def.num_components, 32), &tex->def);
      nir_def_rewrite_uses_after_instr(&tex->def, r, nir_def_instr(r));
      return true;
   }
   if (!tex->is_array || tex->sampler_dim != GLSL_SAMPLER_DIM_2D || nco != 3 || tex->op == nir_texop_txs || tex->op == nir_texop_query_levels || tex->op == nir_texop_texture_samples || tex->op == nir_texop_lod)
      return false;
   if (nir_scalar_is_const(nir_scalar_resolved(co, 2)))
      return false;
   b->cursor = nir_before_instr(instr);
   nir_def *layers = nir_iadd_imm(b, nir_iand_imm(b, nir_ushr_imm(b, ts_word(b, t, 3), 14), 0x3fff), 1);
   nir_def *z = nir_fmin(b, nir_fmax(b, nir_fround_even(b, nir_channel(b, co, 2)), nir_imm_float(b, 0.0f)), nir_u2f32(b, nir_iadd_imm(b, layers, -1)));
   nir_def *v[3] = {nir_channel(b, co, 0), nir_channel(b, co, 1), z};
   nir_src_rewrite(&tex->src[ci].src, nir_vec(b, v, 3));
   return true;
}
static bool is_tstate_load(nir_instr *instr)
{
   if (instr->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_ubo)
      return false;
   nir_scalar s = nir_scalar_resolved(nir_instr_as_intrinsic(instr)->src[0].ssa, 0);
   return nir_scalar_is_const(s) && nir_scalar_as_uint(s) == AGX3_PS_TSTATE_UBO;
}

/* PSUAV (AGX3_GG_PSUAV, agx3_binding.h AGX3_PS_UAV_BIND0): the UAV buffers of a pixel shader.  Every UAV u<n> (SSBO index AGX3_PS_UAV_BIND0 + n) takes, in register order, the first pixel CBV cell
 * b<m> that the program does not read (`used`: its CBVs and the constant-data buffer); the SSBO index becomes the buffer slot 2 + m.  agx3_opts.ps_uav_* carry the map, the side effects and
 * [earlydepthstencil] to the back end and to agx3c_compile.c (binding class 1).  Returns NULL or the refusal. */
struct psuav_scan { unsigned regs, srv; uint64_t srvm[2]; bool side; };   /* S5W1: srvm = the pixel buffer SRVs t<n> (n < 128) that are only loaded */
static bool psuav_index(nir_intrinsic_instr *in, nir_src **src)
{
   switch (in->intrinsic) {
   case nir_intrinsic_load_ssbo: case nir_intrinsic_ssbo_atomic: case nir_intrinsic_ssbo_atomic_swap: case nir_intrinsic_get_ssbo_size:
      *src = &in->src[0];
      return true;
   case nir_intrinsic_store_ssbo:
      *src = &in->src[1];
      return true;
   default:
      return false;
   }
}
static bool psuav_collect(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct psuav_scan *ps = data;
   nir_src *src;
   (void)b;
   if (!psuav_index(in, &src))
      return false;
   if (in->intrinsic == nir_intrinsic_get_ssbo_size)
      return false;           /* PSBUFSZ: a size query reads the size table (psbufsz_lower), not the buffer: no cell for the buffer, no refusal for an SRV */
   nir_scalar sc = nir_scalar_resolved(src->ssa, 0);
   unsigned v = nir_scalar_is_const(sc) ? nir_scalar_as_uint(sc) : ~0u;
   if (v >= AGX3_PS_UAV_BIND0 && v < AGX3_PS_UAV_BIND0 + AGX3_PS_UAV_MAX)
      ps->regs |= 1u << (v - AGX3_PS_UAV_BIND0);
   else if (v < 128u && in->intrinsic == nir_intrinsic_load_ssbo)      /* S5W1 (AGX3C_GG_PSUAV): a loaded buffer SRV t<v> (raw / structured) = a pixel buffer cell like a UAV, binding class 10 */
      ps->srvm[v >> 6] |= 1ull << (v & 63u);
   else
      ps->srv = 1;
   if (in->intrinsic != nir_intrinsic_load_ssbo && in->intrinsic != nir_intrinsic_get_ssbo_size)
      ps->side = true;
   return false;
}
static bool psuav_rewrite(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)data;
   nir_src *src;
   if (!psuav_index(in, &src))
      return false;
   nir_scalar sc = nir_scalar_resolved(src->ssa, 0);
   unsigned reg = nir_scalar_as_uint(sc);
   reg = reg >= AGX3_PS_UAV_BIND0 ? reg - AGX3_PS_UAV_BIND0 : 0x80u | reg;       /* S5W1: key of a buffer SRV = 0x80 | t register */
   for (unsigned k = 0; k < agx3_opts.ps_uav_n; k++)
      if (agx3_opts.ps_uav_reg[k] == reg) {
         b->cursor = nir_before_instr(&in->instr);
         nir_src_rewrite(src, nir_imm_int(b, (int)agx3_opts.ps_uav_slot[k]));
         return true;
      }
   return false;
}
static bool is_imgst_load(nir_instr *instr)
{
   if (instr->type != nir_instr_type_intrinsic || nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_load_ubo)
      return false;
   nir_scalar s = nir_scalar_resolved(nir_instr_as_intrinsic(instr)->src[0].ssa, 0);
   return nir_scalar_is_const(s) && nir_scalar_as_uint(s) == AGX3_PS_IMGST_UBO;
}
/* CAPIMPL5: the RW textures of a pixel shader (binding AGX3_PS_UAV_BIND0 + n, agx3c_dxil.c remap_uav): element k = rank in register order (agx3_binding.h AGX3_PS_IMG_*).  Returns whether
 * one is stored to (a side effect, as a UAV buffer store). */
static bool psimg_scan(nir_shader *nir)
{
   bool reg[AGX3_PS_UAV_MAX] = {false}, store = false;
   agx3_opts.ps_img_n = 0;
   agx3_opts.ps_img_form = 0;
   nir_foreach_variable_with_modes(var, nir, nir_var_image | nir_var_uniform)
      if (glsl_type_is_image(glsl_without_array(var->type)) && var->data.descriptor_set == 0 && var->data.binding >= AGX3_PS_UAV_BIND0 &&
          var->data.binding < AGX3_PS_UAV_BIND0 + AGX3_PS_UAV_MAX && glsl_get_sampler_dim(glsl_without_array(var->type)) != GLSL_SAMPLER_DIM_BUF)   /* PSBUFSZ: a typed buffer is no RW texture */
         reg[var->data.binding - AGX3_PS_UAV_BIND0] = true;
   for (unsigned r = 0; r < AGX3_PS_UAV_MAX; r++)
      if (reg[r])
         agx3_opts.ps_img_reg[agx3_opts.ps_img_n++] = r;
   bool load = false, atomic = false, plain = false;
   nir_foreach_function_impl(impl, nir)
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block) {
            nir_intrinsic_op op;
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            op = nir_instr_as_intrinsic(instr)->intrinsic;
            if (op == nir_intrinsic_image_deref_store || op == nir_intrinsic_image_deref_atomic || op == nir_intrinsic_image_deref_atomic_swap)
               store = true;
            if (op == nir_intrinsic_image_deref_load || is_imgst_load(instr))      /* PSIMGSZ: a size query reads the read-state array like a load (a write-only program that queries the size keeps it, UAV-DECODE 2.1 point 2) */
               load = plain = true;
            else if (op == nir_intrinsic_image_deref_store)
               plain = true;
            else if (op == nir_intrinsic_image_deref_atomic || op == nir_intrinsic_image_deref_atomic_swap)
               atomic = true;
         }
   if (agx3_opts.ps_img_n)      /* G7IMPLB2: the window form (agx3_binding.h AGX3_PSF_*) */
      agx3_opts.ps_img_form = (nir->info.fs.early_fragment_tests ? AGX3_PSF_EARLY : 0) | (!load && !atomic ? AGX3_PSF_WONLY : 0) | (atomic ? AGX3_PSF_ATOMIC : 0) | (plain ? AGX3_PSF_PLAIN : 0);
   return store;
}
/* PSIMGRO: Apple compiles a READ-ONLY RW texture of a pixel shader exactly like an SRV (oracle fs_2d_ro / fs_arr_ro / fs_r32rw, UAV2-DECODE 2.4): texture pair U0/8, sampler pair U2/8, the size from the
 * state words, no late window.  A shader with no store / atomic to any image: every RW texture variable becomes a texture variable (nir_lower_readonly_images_to_tex: load -> txf, size -> txs) at the lowest
 * texture register the shader does not use; agx3_opts.ps_roimg_* names (u register -> t register) for the UMD, which binds the UAV's resource there as an SRV. */
static bool psimg_has_store(nir_shader *nir)
{
   nir_foreach_function_impl(impl, nir)
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block)
            if (instr->type == nir_instr_type_intrinsic) {
               const nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
               if (op == nir_intrinsic_image_deref_store || op == nir_intrinsic_image_deref_atomic || op == nir_intrinsic_image_deref_atomic_swap)
                  return true;
            }
   return false;
}
static void psimg_ro_to_tex(nir_shader *nir)
{
   bool tused[128] = {false};
   unsigned nimg = 0;

   agx3_opts.ps_roimg_n = 0;
   if (psimg_has_store(nir))
      return;
   nir_foreach_variable_with_modes(var, nir, nir_var_uniform)
      if (var->data.descriptor_set == 0 && glsl_type_is_texture(glsl_without_array(var->type)) && var->data.binding < 128)
         tused[var->data.binding] = true;
   nir_foreach_variable_with_modes(var, nir, nir_var_image | nir_var_uniform)
      if (glsl_type_is_image(glsl_without_array(var->type)) && var->data.descriptor_set == 0 && var->data.binding >= AGX3_PS_UAV_BIND0 && var->data.binding < AGX3_PS_UAV_BIND0 + AGX3_PS_UAV_MAX &&
          glsl_get_sampler_dim(glsl_without_array(var->type)) != GLSL_SAMPLER_DIM_BUF) {      /* a typed buffer is no RW texture (PSBUFSZ serves its size) */
         var->data.access |= ACCESS_NON_WRITEABLE;
         nimg++;
      }
   if (!nimg)
      return;
   nir_lower_readonly_images_to_tex(nir, true);
   nir_foreach_variable_with_modes(var, nir, nir_var_uniform)
      if (glsl_type_is_texture(glsl_without_array(var->type)) && var->data.descriptor_set == 0 && var->data.binding >= AGX3_PS_UAV_BIND0 && var->data.binding < AGX3_PS_UAV_BIND0 + AGX3_PS_UAV_MAX &&
          agx3_opts.ps_roimg_n < 8) {
         unsigned t = 0;
         while (t < 127 && tused[t])
            t++;
         tused[t] = true;
         agx3_opts.ps_roimg_u[agx3_opts.ps_roimg_n] = var->data.binding - AGX3_PS_UAV_BIND0;
         agx3_opts.ps_roimg_t[agx3_opts.ps_roimg_n++] = t;
         var->data.binding = t;
      }
}
static bool is_image_deref(nir_instr *instr)
{
   if (instr->type != nir_instr_type_deref)
      return false;
   nir_deref_instr *d = nir_instr_as_deref(instr);
   while (d && d->deref_type != nir_deref_type_var)
      d = nir_deref_instr_parent(d);
   return d && d->var && glsl_type_is_image(glsl_without_array(d->var->type));
}

/* PSIMGSZ (AGX3_GG_PSIMGSZ, UAV-DECODE section 2): GetDimensions of a pixel RW texture = Apple's arithmetic on the words of its read state (ts_size: width_m1 = (w1:w0) >> 28 & 0x7fff, height_m1 = w1 >> 11 & 0x7fff,
 * layers / depth = (w3 >> 14) + 1, first level from w5 when w1 bit 28), no driver table.  k = the texture's rank among the RW textures in register order (psimg_scan). */
static bool psimg_size_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   (void)data;
   if (in->intrinsic != nir_intrinsic_image_deref_size || nir_intrinsic_image_dim(in) == GLSL_SAMPLER_DIM_BUF || in->def.bit_size != 32)
      return false;
   nir_deref_instr *d = nir_src_as_deref(in->src[0]);
   if (!d || d->deref_type != nir_deref_type_var || d->var->data.descriptor_set != 0 || d->var->data.binding < AGX3_PS_UAV_BIND0 || d->var->data.binding >= AGX3_PS_UAV_BIND0 + AGX3_PS_UAV_MAX)
      return false;
   unsigned k = 0;
   nir_foreach_variable_with_modes(var, b->shader, nir_var_image | nir_var_uniform)
      if (glsl_type_is_image(glsl_without_array(var->type)) && var->data.descriptor_set == 0 && var->data.binding >= AGX3_PS_UAV_BIND0 &&
          var->data.binding < d->var->data.binding)
         k++;
   const enum glsl_sampler_dim dim = nir_intrinsic_image_dim(in);
   if (dim != GLSL_SAMPLER_DIM_2D && dim != GLSL_SAMPLER_DIM_3D && dim != GLSL_SAMPLER_DIM_1D)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   ts_blk = AGX3_PS_IMGST_UBO;
   nir_def *v = ts_size(b, k, NULL, dim, nir_intrinsic_image_array(in), in->def.num_components);
   ts_blk = AGX3_PS_TSTATE_UBO;
   nir_def_replace(&in->def, v);
   return true;
}

/* PSBUFSZ (UAV2-DECODE finding 5): GetDimensions of a raw / structured / typed buffer in a pixel shader.  Apple has no size query for raw / structured device buffers (the driver supplies the size), and for a typed
 * buffer its length table (g8_frag_bufsize) is built by the driver as well; ours is one pixel CBV cell b<m> (the UMD fills it from an internal constant buffer) that the program does not read, 16 bytes per queried
 * resource in ascending key order (key = t<n> for n < 16, 16 + u<n> for a UAV; word 0 = the view's bytes for a raw / structured buffer, its elements for a typed one: agxumd_d11state.c psbufsz_words).
 * Reported as binding class 12 (reg = m, slot = the buffer slot of the cell) and one class 13 per entry (reg = key, slot = entry index). */
static int psbufsz_key(nir_intrinsic_instr *in, nir_tex_instr *tex)
{
   if (in && in->intrinsic == nir_intrinsic_get_ssbo_size) {
      nir_scalar sc = nir_scalar_resolved(in->src[0].ssa, 0);
      if (!nir_scalar_is_const(sc))
         return -2;
      const unsigned v = nir_scalar_as_uint(sc);
      if (v >= AGX3_PS_UAV_BIND0 && v < AGX3_PS_UAV_BIND0 + AGX3_PS_UAV_MAX)
         return 16 + (int)(v - AGX3_PS_UAV_BIND0);
      return v < 16 ? (int)v : -2;
   }
   nir_variable *var = in ? nir_intrinsic_get_var(in, 0) : nir_deref_instr_get_variable(nir_src_as_deref(tex->src[0].src));
   if (!var || var->data.descriptor_set != 0)
      return -2;
   if (var->data.binding >= AGX3_PS_UAV_BIND0 && var->data.binding < AGX3_PS_UAV_BIND0 + AGX3_PS_UAV_MAX)
      return 16 + (int)(var->data.binding - AGX3_PS_UAV_BIND0);
   return var->data.binding < 16 ? (int)var->data.binding : -2;
}
static bool psbufsz_is_query(nir_instr *instr, nir_intrinsic_instr **in, nir_tex_instr **tex)
{
   *in = NULL;
   *tex = NULL;
   if (instr->type == nir_instr_type_intrinsic) {
      nir_intrinsic_instr *i = nir_instr_as_intrinsic(instr);
      if (i->intrinsic == nir_intrinsic_get_ssbo_size) { *in = i; return true; }
      if (i->intrinsic == nir_intrinsic_image_deref_size && nir_intrinsic_image_dim(i) == GLSL_SAMPLER_DIM_BUF) { *in = i; return true; }
   } else if (instr->type == nir_instr_type_tex) {
      nir_tex_instr *t = nir_instr_as_tex(instr);
      if (t->op == nir_texop_txs && t->sampler_dim == GLSL_SAMPLER_DIM_BUF) { *tex = t; return true; }
   }
   return false;
}
static const char *psbufsz_lower(nir_shader *nir, unsigned used, unsigned taken)
{
   unsigned keys = 0, n = 0, cell = 0, ssbo_keys = 0;
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);

   nir_foreach_block(block, impl)
      nir_foreach_instr(instr, block) {
         nir_intrinsic_instr *in;
         nir_tex_instr *tex;
         if (!psbufsz_is_query(instr, &in, &tex))
            continue;
         const int k = psbufsz_key(in, tex);
         if (k < 0)
            return "unsupported: a size query of an indirect or out-of-range buffer register in a pixel shader (PSBUFSZ serves t0..t15 and u0..u7)";
         keys |= 1u << k;
         if (in && in->intrinsic == nir_intrinsic_get_ssbo_size)
            ssbo_keys |= 1u << k;      /* PSBUFSZ2 (UAVCS C3): a raw / structured query takes BYTES, a typed one ELEMENTS, whatever the view is */
      }
   if (!keys)
      return NULL;
   while (cell < AGX3_BL_CBV_SLOTS && ((used | taken) >> cell & 1))
      cell++;
   if (cell >= AGX3_BL_CBV_SLOTS)
      return "unsupported: the size table of a pixel shader needs a free constant buffer cell (PSBUFSZ)";
   unsigned nkeys = 0;
   for (unsigned k = 0; k < 24; k++)
      nkeys += keys >> k & 1;
   if (nkeys > 4)
      return "unsupported: a pixel shader queries the size of more than 4 buffers (PSBUFSZ)";
   unsigned entry[24] = {0};
   for (unsigned k = 0; k < 24; k++)
      if (keys >> k & 1) {
         entry[k] = n++;
         if (ssbo_keys >> k & 1)
            agx3_opts.ps_bsz_ssbo |= 1u << agx3_opts.ps_bsz_n;
         agx3_opts.ps_bsz_key[agx3_opts.ps_bsz_n++] = k;
      }
   agx3_opts.ps_bsz_cell = cell + 1;
   nir_builder b = nir_builder_create(impl);
   nir_foreach_block_safe(block, impl)
      nir_foreach_instr_safe(instr, block) {
         nir_intrinsic_instr *in;
         nir_tex_instr *tex;
         if (!psbufsz_is_query(instr, &in, &tex))
            continue;
         nir_def *def = in ? &in->def : &tex->def;
         const int k = psbufsz_key(in, tex);
         b.cursor = nir_before_instr(instr);
         nir_def *w = nir_load_ssbo(&b, 1, 32, nir_imm_int(&b, (int)AGX3_PS_CBV_BUFFER_SLOT(cell)), nir_imm_int(&b, (int)(16 * entry[k])), .access = ACCESS_CAN_REORDER, .align_mul = 4, .align_offset = 0);
         if (def->num_components > 1) {
            nir_def *c[4] = {w, w, w, w};
            w = nir_vec(&b, c, def->num_components);
         }
         nir_def_replace(def, w);
      }
   return NULL;
}

static const char *psuav_lower(nir_shader *nir, unsigned used)
{
   struct psuav_scan ps = {0};
   agx3_opts.ps_bsz_n = agx3_opts.ps_bsz_cell = agx3_opts.ps_bsz_ssbo = 0;
   nir_shader_intrinsics_pass(nir, psuav_collect, nir_metadata_all, &ps);
   if (ps.srv)
      return "unsupported: a buffer SRV (t register) or an indirect UAV index in a pixel shader (PSUAV serves the UAV buffers u0..u7 with constant indices; pixel buffer SRVs are open, PSUAV.md)";
   unsigned m = 0;
   for (unsigned r = 0; r < AGX3_PS_UAV_MAX; r++) {
      if (!(ps.regs >> r & 1))
         continue;
      while (m < AGX3_BL_CBV_SLOTS && (used >> m & 1))
         m++;
      if (m >= AGX3_BL_CBV_SLOTS)
         return "unsupported: the pixel shader's constant buffers and UAVs need more than the 14 pairs of the 32-word pixel window (PSUAV)";
      agx3_opts.ps_uav_reg[agx3_opts.ps_uav_n] = r;
      agx3_opts.ps_uav_slot[agx3_opts.ps_uav_n++] = AGX3_PS_CBV_BUFFER_SLOT(m);
      m++;
   }
   for (unsigned r = 0; r < 128; r++) {       /* S5W1: the pixel buffer SRVs take cells after the UAVs (key 0x80 | r) */
      if (!(ps.srvm[r >> 6] >> (r & 63u) & 1))
         continue;
      while (m < AGX3_BL_CBV_SLOTS && (used >> m & 1))
         m++;
      if (m >= AGX3_BL_CBV_SLOTS || agx3_opts.ps_uav_n >= 8)
         return "unsupported: the pixel shader's constant buffers, UAVs and buffer SRVs need more than the 14 pairs of the 32-word pixel window or 8 entries (PSUAV)";
      agx3_opts.ps_uav_reg[agx3_opts.ps_uav_n] = 0x80u | r;
      agx3_opts.ps_uav_slot[agx3_opts.ps_uav_n++] = AGX3_PS_CBV_BUFFER_SLOT(m);
      m++;
   }
   agx3_opts.ps_uav_side = ps.side || psimg_scan(nir);
   agx3_opts.ps_uav_early = nir->info.fs.early_fragment_tests;
   if (agx3_opts.ps_uav_n)
      nir_shader_intrinsics_pass(nir, psuav_rewrite, nir_metadata_control_flow, NULL);
   {      /* after the rewrite: the table's slot must not be taken for a UAV / SRV key */
      unsigned taken = 0;
      for (unsigned k = 0; k < agx3_opts.ps_uav_n; k++)
         taken |= 1u << (agx3_opts.ps_uav_slot[k] - AGX3_PS_CBV_FIRST_SLOT);
      return psbufsz_lower(nir, used, taken);
   }
   return NULL;
}

/* DYNIDX, DYNIDX-DECODE.md C1 / C2: the local arrays dxilconv emits for fxc's indexable temporaries are written by constant-index stores in the entry block; a constant table
 * becomes the existing select chain (agx3c_promote_const_stores + agx3c_lower_const_arrays), any other dynamically indexed function_temp array up to 64 words an if-else tree over the index
 * (Apple keeps arrays up to 32 words in registers as isel select chains, M1 oracle).  The vertex program refuses control flow, so there the trees are turned into selects. */
static void dynidx_lower(nir_shader *nir, bool vertex);
static void dynidx_lower_n(nir_shader *nir, bool vertex, unsigned max_words);
/* OITCHAIN part B (OITB-DECODE B3): the same lowering for a compute kernel (a dynamically indexed local array: SortAndRenderCS's float fDepth[32]) */
/* OITCHAIN part B (OITB B3): dxilconv gives fxc's indexable temporary `x0[32], 4` (a float4 per element, one component used) the type uint[128] and indexes it with 4 * i; a 128-way if-else tree per access made
 * SortAndRenderCS 55640 bytes (a compute kernel is at most 45056).  A scalar function_temp array whose every access is a deref_array at a multiple of 4 (ishl x, 2 / imul x, 4 / a constant) becomes
 * uint[n / 4] indexed by x. */
static bool stride4_index(nir_src *src, nir_def **base, unsigned *cval, bool *is_const)
{
   nir_scalar s = nir_scalar_resolved(src->ssa, 0);

   if (nir_scalar_is_const(s)) {
      if (nir_scalar_as_uint(s) % 4)
         return false;
      *is_const = true;
      *cval = nir_scalar_as_uint(s) / 4;
      return true;
   }
   *is_const = false;
   if (!nir_scalar_is_alu(s))
      return false;
   const nir_op op = nir_scalar_alu_op(s);
   if (op != nir_op_ishl && op != nir_op_imul)
      return false;
   for (unsigned k = 0; k < 2; k++) {
      nir_scalar a = nir_scalar_chase_alu_src(s, k), b = nir_scalar_chase_alu_src(s, 1 - k);
      nir_scalar bc = nir_scalar_resolved(b.def, b.comp);

      if (!nir_scalar_is_const(bc))
         continue;
      if ((op == nir_op_ishl && k == 0 && nir_scalar_as_uint(bc) == 2) || (op == nir_op_imul && nir_scalar_as_uint(bc) == 4)) {
         if (a.def->num_components != 1 || a.def->bit_size != 32)
            return false;
         *base = a.def;
         return true;
      }
   }
   return false;
}

static bool compress_stride4_arrays(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool prog = false;

   nir_foreach_function_temp_variable(var, impl) {
      const struct glsl_type *t = var->type;
      if (!glsl_type_is_array(t) || !glsl_type_is_scalar(glsl_get_array_element(t)) || glsl_get_length(t) % 4 || glsl_get_length(t) < 8)
         continue;
      bool ok = true;
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (!ok || instr->type != nir_instr_type_deref)
               continue;
            nir_deref_instr *d = nir_instr_as_deref(instr);
            if (d->deref_type == nir_deref_type_var && d->var == var) {
               if (nir_def_used_by_if(&d->def)) { ok = false; continue; }
               nir_foreach_use(u, &d->def) {
                  nir_instr *ui = nir_src_use_instr(u);
                  nir_def *bb; unsigned cv; bool isc;
                  if (ui->type != nir_instr_type_deref || nir_instr_as_deref(ui)->deref_type != nir_deref_type_array || !stride4_index(&nir_instr_as_deref(ui)->arr.index, &bb, &cv, &isc)) {
                     ok = false;
                     break;
                  }
                  nir_deref_instr *a = nir_instr_as_deref(ui);
                  if (nir_def_used_by_if(&a->def)) { ok = false; break; }
                  nir_foreach_use(au, &a->def) {
                     nir_instr *aui = nir_src_use_instr(au);
                     if (aui->type != nir_instr_type_intrinsic || (nir_instr_as_intrinsic(aui)->intrinsic != nir_intrinsic_load_deref && nir_instr_as_intrinsic(aui)->intrinsic != nir_intrinsic_store_deref)) {
                        ok = false;
                        break;
                     }
                  }
               }
            }
         }
      }
      if (!ok)
         continue;
      const struct glsl_type *nt = glsl_array_type(glsl_get_array_element(t), glsl_get_length(t) / 4, 0);
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_deref)
               continue;
            nir_deref_instr *d = nir_instr_as_deref(instr);
            if (d->deref_type == nir_deref_type_var && d->var == var) {
               nir_foreach_use(u, &d->def) {
                  nir_deref_instr *a = nir_instr_as_deref(nir_src_use_instr(u));
                  nir_def *bb = NULL; unsigned cv = 0; bool isc = false;
                  stride4_index(&a->arr.index, &bb, &cv, &isc);
                  nir_builder b = nir_builder_at(nir_before_instr(&a->instr));
                  nir_src_rewrite(&a->arr.index, isc ? nir_imm_int(&b, (int)cv) : bb);
               }
               d->type = nt;
            }
         }
      }
      var->type = nt;
      prog = true;
   }
   if (prog)
      nir_progress(true, impl, nir_metadata_none);
   return prog;
}

void agx3c_dynidx_lower_cs(nir_shader *nir)
{
   compress_stride4_arrays(nir);
   dynidx_lower_n(nir, false, 128);      /* the dxilconv form of SortAndRenderCS merges fDepth[32] and color[8] into one uint[128] */
}

static void dynidx_lower(nir_shader *nir, bool vertex)
{
   dynidx_lower_n(nir, vertex, 64);
}

static void dynidx_lower_n(nir_shader *nir, bool vertex, unsigned max_words)
{
   agx3c_promote_const_stores(nir);
   agx3c_lower_const_arrays(nir);
   /* DYNIDXFIX: a constant table that is still an array with a constant_initializer (GetSamplePosition's vec2 table, SMALLS / SMPLUT) must not reach nir_lower_vars_to_ssa (it asserts on an initializer, a
    * release build mis-lowers it and the pixel program then refuses with the fs_tex depth message): the vec2 table goes to its select chain now, any other initializer becomes stores */
   nir_shader_intrinsics_pass(nir, lower_vec2_lut_instr, nir_metadata_control_flow, NULL);
   nir_lower_variable_initializers(nir, nir_var_function_temp);
   nir_lower_indirect_derefs_to_if_else_trees(nir, nir_var_function_temp, max_words);
   nir_lower_vars_to_ssa(nir);
   nir_lower_undef_to_zero(nir, NULL);      /* a never written element is undefined and refused by the pixel scan */
   nir_opt_constant_folding(nir);
   nir_opt_dce(nir);
   if (vertex) {
      nir_opt_peephole_select_options po = {.limit = ~0u, .indirect_load_ok = true, .expensive_alu_ok = true};
      nir_opt_peephole_select(nir, &po);
      nir_opt_dce(nir);
   }
}

/* MIN16ALU, DYNIDX-DECODE.md C3: min16int / min16uint arithmetic arrives as 16-bit integer ALU; D3D min precision is a minimum, so it is computed in 32 bits.  Only an ALU whose result
 * and every source are 16-bit integers (a u2u16 of a 32-bit source is left: nir_lower_bit_size asserts on mixed widths). */
static unsigned min16alu_bit_size_cb(const nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_alu)
      return 0;
   const nir_alu_instr *a = nir_instr_as_alu(instr);
   if (a->def.bit_size != 16 || nir_alu_type_get_base_type(nir_op_infos[a->op].output_type) == nir_type_float)
      return 0;
   for (unsigned i = 0; i < nir_op_infos[a->op].num_inputs; i++)
      if (nir_alu_type_get_base_type(nir_op_infos[a->op].input_types[i]) == nir_type_float || nir_src_bit_size(a->src[i].src) != 16)
         return 0;
   return 32;
}

/* refusals that need the whole shader: discard (E21.1), texture (E21.1), any other resource access. Returns the message or NULL. */
static const char *frag_scan(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   if (agx3_opts.ps_img_n)
      nir_foreach_block(block, impl)
         nir_foreach_instr(instr, block)
            if (instr->type == nir_instr_type_tex || is_tstate_load(instr))
               return "unsupported: an SRV texture or sampler together with RW textures in a pixel shader (CAPIMPL5: the RW-texture window serves the write / read states of the RW textures only)";
   if (!agx3_opts.frag_texture)
   nir_foreach_block(block, impl)
      nir_foreach_instr(instr, block)
         if (instr->type == nir_instr_type_tex || is_tstate_load(instr))      /* TEXOPS: a size query reads the texture-state array: the general texture path */
            return "unsupported: texture sample in a fragment shader (the captured fs_tex moves the coordinates through `f32mul` into a uniform register) (E21.1: the black box loses the destination token of uniform-register writes)";
   nir_foreach_block(block, impl)
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_intrinsic) {
            switch (nir_instr_as_intrinsic(instr)->intrinsic) {
            case nir_intrinsic_demote:
            case nir_intrinsic_terminate:
               return "unsupported: discard / demote (the captured fs_discard builds the coverage with `copy` into a uniform register) (E21.1: the black box loses the destination token of uniform-register writes)";
            case nir_intrinsic_load_ssbo:
            case nir_intrinsic_store_ssbo:
               break;
            case nir_intrinsic_load_push_constant:
            case nir_intrinsic_load_vulkan_descriptor:
            case nir_intrinsic_vulkan_resource_index:
               return "unsupported: buffer / push-constant access in a fragment shader (no captured fragment program reads a buffer, Q24.2; constants go through --consts uniform)";
            default:
               break;
            }
         }
         if (instr->type == nir_instr_type_deref && !agx3_opts.frag_texture && !(agx3_opts.ps_img_n && is_image_deref(instr)))
            return "unsupported: a texture / sampler / buffer variable (E21.1 for textures: the black box loses the destination token of uniform-register writes; no fragment capture reads a buffer, Q24.2)";
      }
   return NULL;
}

static nir_shader *frag_spirv_to_nir(const char *path, char *err, size_t errsz)
{
   FILE *f = fopen(path, "rb");
   if (!f) {
      snprintf(err, errsz, "%s: %s", path, strerror(errno));
      return NULL;
   }
   fseek(f, 0, SEEK_END);
   long len = ftell(f);
   fseek(f, 0, SEEK_SET);
   uint32_t *words = malloc(len);
   if (fread(words, 1, len, f) != (size_t)len || len % 4) {
      fclose(f);
      free(words);
      snprintf(err, errsz, "%s: cannot read SPIR-V", path);
      return NULL;
   }
   fclose(f);
   nir_shader *nir = agx3c_frag_spirv_to_nir_mem(words, len / 4, err, errsz);
   free(words);
   return nir;
}

static bool vert_lower_resource(nir_builder *b, nir_intrinsic_instr *in, void *data);   /* defined with the vertex front end below: a constant buffer is the same lowering in both stages */

/* the same lowering from a SPIR-V image in memory (the library entry, native/agx3c_compile.c) */
nir_shader *agx3c_frag_spirv_to_nir_mem(const uint32_t *words, size_t nwords, char *err, size_t errsz)
{
   return agx3c_frag_spirv_to_nir_cbuf(words, nwords, err, errsz, NULL, 0, NULL, NULL);
}

/* section 16: the pixel CBV slots (b0 / b1) the program reads with a constant block index */
static bool ubo_mask(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic == nir_intrinsic_load_ubo) {
      nir_scalar s = nir_scalar_resolved(in->src[0].ssa, 0);       /* the block index is still a channel of the resource-index vector here */
      if (nir_scalar_is_const(s) && nir_scalar_as_uint(s) == AGX3_PS_IMGST_UBO)
         return false;                  /* PSIMGSZ: a read-state word, not a constant buffer */
      *(unsigned *)data |= nir_scalar_is_const(s) && nir_scalar_as_uint(s) < 32 ? 1u << nir_scalar_as_uint(s) : ~0u;
   }
   return false;
}

/* cdata != NULL (section 16): local constant tables read with a dynamic index go into a constant-data buffer bound at the first pixel CBV slot the program does not read (*cslot = n of b<n>,
 * U(4 + 2n)/8), the compute form of section 15.2; *cwords = 0 when there is none or both slots are taken (the select chains stay). */
nir_shader *agx3c_frag_spirv_to_nir_cbuf(const uint32_t *words, size_t nwords, char *err, size_t errsz, uint32_t *cdata, unsigned cap, unsigned *cwords, unsigned *cslot)
{
   struct spirv_to_nir_options so = {
      .environment = NIR_SPIRV_VULKAN,
      .ssbo_addr_format = nir_address_format_32bit_index_offset,
      .ubo_addr_format = nir_address_format_32bit_index_offset,
      .global_addr_format = nir_address_format_64bit_global,
      .shared_addr_format = nir_address_format_32bit_offset,
      .temp_addr_format = nir_address_format_32bit_offset,
      .constant_addr_format = nir_address_format_64bit_global,
      .push_const_addr_format = nir_address_format_32bit_offset,
   };
   /* MSAA5 G-B (SMPLUT): dxil-spirv's GetRenderTargetSamplePosition / GetRenderTargetSampleCount read the pipeline's rasterizer sample count from spec constant 0 (default 1) */
   struct nir_spirv_specialization *spec = NULL;
   if ((agx3_opts.gg_mask & AGX3_GG_SMPLUT) && agx3_opts.fe_ms > 1 && (spec = vtn_alloc_specialization(1))) {
      uint32_t cnt = agx3_opts.fe_ms;
      vtn_add_specialization_entry(spec, 0, 0, sizeof cnt, &cnt, false);
   }
   nir_shader *nir = spirv_to_nir(words, nwords, spec, MESA_SHADER_FRAGMENT, "main", &so, &agx3c_nir_options);
   if (spec) vtn_free_specialization(spec);
   if (!nir) {
      snprintf(err, errsz, "spirv_to_nir failed (not a fragment shader with an entry point `main`?)");
      return NULL;
   }
   nir_validate_shader(nir, "spirv_to_nir (fragment)");
   nir_lower_variable_initializers(nir, nir_var_function_temp | nir_var_shader_out);
   nir_lower_returns(nir);
   nir_inline_functions(nir);
   nir_remove_non_entrypoints(nir);
   nir_opt_deref(nir);
   nir_lower_vars_to_ssa(nir);
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_lower_io_vars_to_temporaries(nir, impl, nir_var_shader_out);
   nir_lower_global_vars_to_local(nir);
   nir_split_var_copies(nir);
   nir_lower_var_copies(nir);
   nir_lower_vars_to_ssa(nir);
   nir_lower_explicit_io(nir, nir_var_mem_ssbo | nir_var_mem_ubo, nir_address_format_32bit_index_offset);   /* PS CBV: load_ubo with the binding as the index (agx3_binding.h, the pixel window U4/8, U6/8) */
   nir_shader_intrinsics_pass(nir, vert_lower_resource, nir_metadata_control_flow, NULL);
   nir_lower_system_values(nir);
   {      /* PSTBUF (UAVCS P1): RWBuffer<T> / Buffer<T> -> the raw buffer forms, before the RW-texture scan sees a BUF image store as a plain texture store */
      if (!agx3c_lower_typed_buf_ps(nir, agx3_opts.typed_fmt, (agx3_opts.gg_mask & AGX3_GG_OITCHAIN) != 0, err, errsz)) {
         ralloc_free(nir);
         return NULL;
      }
   }
   agx3_opts.ps_roimg_n = 0;
   psimg_ro_to_tex(nir);      /* PSIMGRO: before the size lowering and the scan, which then see no RW texture */
   nir_shader_intrinsics_pass(nir, psimg_size_instr, nir_metadata_control_flow, NULL);      /* PSIMGSZ: before psimg_scan, which then sees the size query as a read */
   psimg_scan(nir);                 /* CAPIMPL5: the RW textures (their window moves the CBV cells, below) */
   if (cwords && agx3_opts.ps_img_n)
      *cwords = 0;                     /* CAPIMPL5: no constant-data buffer with RW textures (the select chains stay) */
   else if (cwords) {
      unsigned used = 0, n;
      *cwords = 0;
      nir_shader_intrinsics_pass(nir, ubo_mask, nir_metadata_all, &used);
      for (n = 0; n < AGX3_PS_CBV_SLOTS && (used >> n & 1); n++)
         ;
      if (n < AGX3_PS_CBV_SLOTS && !getenv("AGX3C_NO_CONSTBUF") && (*cwords = agx3c_lower_const_arrays_buf(nir, n, cdata, cap)))
         *cslot = n;
   }
   unsigned used = 0;
   const char *uav_why = NULL;
   nir_shader_intrinsics_pass(nir, ubo_mask, nir_metadata_all, &used);
   if (cwords && *cwords)
      used |= 1u << *cslot;
   agx3_opts.ps_img_cbv = used != 0;
   if (agx3_opts.ps_img_n)
      used = used == ~0u ? ~0u : used << agx3_ps_img_cells() | ((1u << agx3_ps_img_cells()) - 1);   /* CAPIMPL5: CBV b<m> sits in cell m + 2; cells 0 / 1 hold the write states and samplers */
   uav_why = psuav_lower(nir, used);
   agx3_opts.ps_img_cbv |= agx3_opts.ps_uav_n != 0;
   if (!uav_why && (agx3_opts.gg_mask & AGX3_GG_OITCHAIN) && (agx3_opts.ps_img_form & AGX3_PSF_ATOMIC) && agx3_opts.ps_img_n) {
      /* OITCHAIN part B (OITB-DECODE B1): the pair index of the highest CBV / UAV cell (cell m = pair 2 + m); the atomic's handle words move behind it (isel_ps_img_atomic, the UMD window writer) */
      unsigned hi = 0;
      if (agx3_opts.ps_img_cbv && used && used != ~0u)
         for (unsigned m = 0; m < 32; m++)
            if (used >> m & 1)
               hi = 2 + m;      /* the highest set bit (portable: no __builtin_clz, the MSVC build) */
      for (unsigned k = 0; k < agx3_opts.ps_uav_n; k++)
         if (agx3_opts.ps_uav_slot[k] > hi)
            hi = agx3_opts.ps_uav_slot[k];
      agx3_opts.ps_img_form |= hi << AGX3_PSF_PAIRS_SHIFT;
   }
   if (uav_why) {
      snprintf(err, errsz, "%s", uav_why);
      ralloc_free(nir);
      return NULL;
   }
   dynidx_lower(nir, false);
   agx3c_lower_const_arrays(nir);      /* dynamic index into a constant local table (Bicubic / Lanczos weights) -> select chain, as for vertex / compute */
   nir_lower_wpos_center(nir);
   nir_shader_intrinsics_pass(nir, lower_center, nir_metadata_control_flow, NULL);
   /* MSAA5-DECODE: S1SAMPID moved to agx3_compile_shader_key: the sample count is only known there (agx3_opts.ms is 0 here for every pipeline, so the lowering here folded SV_SampleIndex to 0 at 4x too) */
   nir_lower_frag_coord_to_pixel_coord(nir);
   nir_lower_io(nir, nir_var_shader_in | nir_var_shader_out, type_size_vec4, nir_lower_io_use_interpolated_input_intrinsics);
   nir_lower_io_to_scalar(nir, nir_var_shader_in | nir_var_shader_out, NULL, NULL);
   nir_lower_flrp(nir, 32, true);        /* mix() -> a * (1 - t) + b * t (the options say lower_flrp32; the pass has to be run) */
   nir_opt_constant_folding(nir);
   nir_opt_dce(nir);
   nir_validate_shader(nir, "fragment lowered");
   lower_cond_discard(nir);
   nir_opt_dce(nir);
   lower_discard_general(nir);
   agx3c_lower_txf_offset(nir);      /* TEXFORMS2 TXFOFFS: the Load bounds test must see coord + offset */
   if (nir_shader_instructions_pass(nir, lower_texfix_instr, nir_metadata_control_flow, NULL)) {
      nir_opt_cse(nir);          /* one set of state words / level bounds per texture and level, not one per fetch */
      nir_opt_constant_folding(nir);
      nir_opt_dce(nir);
   }
   if (nir_shader_instructions_pass(nir, lower_texops_instr, nir_metadata_control_flow, NULL)) {
      nir_shader_instructions_pass(nir, lower_texops_instr, nir_metadata_control_flow, NULL);    /* the txs a gather4_po lowering added */
      nir_opt_constant_folding(nir);
      nir_opt_dce(nir);
   }
   if (nir_shader_intrinsics_pass(nir, lower_vec2_lut_instr, nir_metadata_control_flow, NULL)) {
      nir_opt_constant_folding(nir);
      nir_opt_dce(nir);
   }
   {
      nir_lower_bit_size(nir, min16alu_bit_size_cb, NULL);
      nir_opt_constant_folding(nir);
      nir_opt_dce(nir);
   }
   const char *why = frag_scan(nir);
   if (why) {
      snprintf(err, errsz, "%s", why);
      ralloc_free(nir);
      return NULL;
   }
   if (getenv("AGX3C_FRAG_NIR"))
      nir_print_shader(nir, stderr);
   return nir;
}

static void jstr(FILE *f, const char *s)
{
   fputc('"', f);
   for (; *s; s++) {
      if (*s == '"' || *s == '\\')
         fputc('\\', f);
      fputc(*s, f);
   }
   fputc('"', f);
}

int agx3c_frag_main(int argc, char **argv)
{
   const char *spv = NULL, *out = NULL, *name = NULL;
   bool print = false;
   for (int i = 2; i < argc; i++) {
      if (!strcmp(argv[i], "--out") && i + 1 < argc)
         out = argv[++i];
      else if (!strcmp(argv[i], "--name") && i + 1 < argc)
         name = argv[++i];
      else if (!strcmp(argv[i], "--rt-format") && i + 1 < argc)
         agx3_opts.rt_format = argv[++i];
      else if (!strcmp(argv[i], "--frag-consts") && i + 1 < argc) {
         const char *m = argv[++i];
         if (!strcmp(m, "uniform"))
            agx3_opts.frag_uniform_consts = true;
         else if (strcmp(m, "ldimm")) {
            fprintf(stderr, "--frag-consts: uniform or ldimm\n");
            return 2;
         }
      } else if (!strcmp(argv[i], "--sample-template"))
         agx3_opts.frag_texture = agx3_opts.frag_tail = true;
      else if (!strcmp(argv[i], "--template-tail"))
         agx3_opts.frag_tail = true;
      else if (!strcmp(argv[i], "--print"))
         print = true;
      else if (argv[i][0] != '-')
         spv = argv[i];
      else {
         fprintf(stderr, "fragment: unknown switch %s\n", argv[i]);
         return 2;
      }
   }
   if (!spv) {
      fprintf(stderr, "usage: agx3c fragment FILE.spv --rt-format F [--name X] [--out DIR] [--frag-consts uniform|ldimm] [--print]\n");
      return 2;
   }
   char nbuf[256];
   if (!name) {
      const char *b = strrchr(spv, '/');
      snprintf(nbuf, sizeof nbuf, "%s", b ? b + 1 : spv);
      char *dot = strrchr(nbuf, '.');
      if (dot)
         *dot = 0;
      name = nbuf;
   }
   char err[512];
   nir_shader *s = frag_spirv_to_nir(spv, err, sizeof err);
   if (!s) {
      fprintf(stderr, "%s: error: %s\n", name, err);
      return 1;
   }
   if (!agx3c_run_pipeline(s, false)) {
      fprintf(stderr, "%s: error: NIR pipeline failed\n", name);
      return 1;
   }
   if (getenv("AGX3C_FRAG_NIR2"))
      nir_print_shader(s, stderr);
   struct agx3_func fn;
   struct agx3_shader_info info;
   agx3_func_init(&fn);
   agx3_opts.no_spill = true;           /* no captured fragment program spills: a register shortage is an error here */
   if (!agx3_compile_shader(s, &fn, &info, err, sizeof err)) {
      fprintf(stderr, "%s: error: %s\n", name, err);
      agx3_func_free(&fn);
      ralloc_free(s);
      return 1;
   }
   char hdr[1024];
   snprintf(hdr, sizeof hdr,
            "; agx3c fragment %s: render target %s, constants via %s\n"
            "; info: slots=%u outputs=%u num_gprs=%u ninstr=%u code_len=unknown\n"
            "; fragment program (main only): no nop before end (s1-design.md F3); first instruction carries flag 0x40 as every captured fragment program does\n"
            "; nothing in this listing has run on hardware\n",
            name, agx3_opts.rt_format, agx3_opts.frag_uniform_consts ? "uniforms" : "ldimm", info.frag_nslots, info.frag_nouts, info.num_gprs, info.ninstr);
   if (print)
      agx3_print_func(stdout, &fn, hdr);
   if (out) {
      char path[1024];
      mkdir(out, 0777);
      snprintf(path, sizeof path, "%s/%s.fs.agx3s", out, name);
      FILE *f = fopen(path, "w");
      if (!f) {
         perror(path);
         return 1;
      }
      agx3_print_func(f, &fn, hdr);
      fclose(f);
      snprintf(path, sizeof path, "%s/%s.fs.info.json", out, name);
      f = fopen(path, "w");
      if (!f) {
         perror(path);
         return 1;
      }
      fprintf(f, "{\n \"name\": ");
      jstr(f, name);
      fprintf(f, ",\n \"rt_format\": ");
      jstr(f, agx3_opts.rt_format);
      fprintf(f, ",\n \"consts\": \"%s\",\n \"num_gprs\": %u,\n \"ninstr\": %u,\n \"outputs\": %u,\n \"nuvst\": 0,\n \"varyings\": [", agx3_opts.frag_uniform_consts ? "uniform" : "ldimm",
              info.num_gprs, info.ninstr, info.frag_nouts);
      for (unsigned k = 0; k < info.frag_nslots; k++)
         fprintf(f, "%s{\"slot\": %u, \"location\": %u, \"component\": %u}", k ? ", " : "", k + 1 + info.frag_slot_base, info.frag_slot_loc[k], info.frag_slot_comp[k]);
      fprintf(f, "],\n \"uniforms\": [");
      for (unsigned k = 0; k < info.frag_nucons; k++) {
         union { float f; uint32_t u; } cv = {.f = info.frag_ucons[k]};
         fprintf(f, "%s{\"u\": %u, \"bits\": \"0x%08x\"}", k ? ", " : "", k, cv.u);
      }
      fprintf(f, "],\n \"pack_codes\": [");
      for (unsigned k = 0; k < info.frag_ncodes && k < 4; k++)
         fprintf(f, "%s%u", k ? ", " : "", info.frag_pack_codes[k]);
      fprintf(f, "]\n}\n");
      fclose(f);
   }
   printf("%s: ok, %u instructions, %u registers, %u interpolation slots, %u outputs\n", name, info.ninstr, info.num_gprs, info.frag_nslots, info.frag_nouts);
   agx3_func_free(&fn);
   ralloc_free(s);
   return 0;
}


/* ---------------------------------------------------------------- s2a: `agx3c vertex FILE.spv --vin L.C=R ... --vout L.C=R ... --name X --out DIR` ----------------------------------------------------------------
 * GLSL vertex shader -> SPIR-V -> NIR (vertex stage; attributes are `load_input`, outputs `store_output`, buffer reads go through the same SSBO lowering as the compute front end) -> the
 * back end in vertex mode (agx3_isel.c "s2a: vertex stage"): the BODY of a vertex program with the attribute registers and the output registers of the base capture pinned.
 * Writes X.vs.agx3s (the body; VFETCH / VUSE pseudos as comments) and X.vs.info.json. docs/VERTEX.md. */
static bool vert_lower_resource(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   switch (in->intrinsic) {
   case nir_intrinsic_vulkan_resource_index:
      b->cursor = nir_before_instr(&in->instr);
      nir_def_replace(&in->def, nir_imm_ivec2(b, nir_intrinsic_binding(in), 0));
      return true;
   case nir_intrinsic_load_vulkan_descriptor:
      nir_def_replace(&in->def, in->src[0].ssa);
      return true;
   default:
      return false;
   }
}

static nir_shader *vert_spirv_to_nir(const char *path, char *err, size_t errsz)
{
   FILE *f = fopen(path, "rb");
   if (!f) {
      snprintf(err, errsz, "%s: %s", path, strerror(errno));
      return NULL;
   }
   fseek(f, 0, SEEK_END);
   long len = ftell(f);
   fseek(f, 0, SEEK_SET);
   uint32_t *words = malloc(len);
   if (fread(words, 1, len, f) != (size_t)len || len % 4) {
      fclose(f);
      free(words);
      snprintf(err, errsz, "%s: cannot read SPIR-V", path);
      return NULL;
   }
   fclose(f);
   nir_shader *nir = agx3c_vert_spirv_to_nir_mem(words, len / 4, err, errsz);
   free(words);
   return nir;
}

/* the same lowering from a SPIR-V image in memory (the library entry, native/agx3c_compile.c) */
nir_shader *agx3c_vert_spirv_to_nir_mem(const uint32_t *words, size_t nwords, char *err, size_t errsz)
{
   struct spirv_to_nir_options so = {
      .environment = NIR_SPIRV_VULKAN,
      .ssbo_addr_format = nir_address_format_32bit_index_offset,
      .ubo_addr_format = nir_address_format_32bit_index_offset,
      .global_addr_format = nir_address_format_64bit_global,
      .shared_addr_format = nir_address_format_32bit_offset,
      .temp_addr_format = nir_address_format_32bit_offset,
      .constant_addr_format = nir_address_format_64bit_global,
      .push_const_addr_format = nir_address_format_32bit_offset,
   };
   nir_shader *nir = spirv_to_nir(words, nwords, NULL, MESA_SHADER_VERTEX, "main", &so, &agx3c_nir_options);
   if (!nir) {
      snprintf(err, errsz, "spirv_to_nir failed (not a vertex shader with an entry point `main`?)");
      return NULL;
   }
   nir_validate_shader(nir, "spirv_to_nir (vertex)");
   nir_split_per_member_structs(nir);          /* gl_Position lives in the gl_PerVertex block */
   nir_lower_variable_initializers(nir, nir_var_function_temp | nir_var_shader_out);
   nir_lower_returns(nir);
   nir_inline_functions(nir);
   nir_remove_non_entrypoints(nir);
   nir_opt_deref(nir);
   nir_lower_vars_to_ssa(nir);
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_lower_io_vars_to_temporaries(nir, impl, nir_var_shader_out);
   nir_lower_global_vars_to_local(nir);
   nir_split_var_copies(nir);
   nir_lower_var_copies(nir);
   nir_lower_vars_to_ssa(nir);
   nir_lower_explicit_io(nir, nir_var_mem_ssbo | nir_var_mem_ubo, nir_address_format_32bit_index_offset);   /* gaps: constant buffers (agx3_binding.h) */
   nir_shader_intrinsics_pass(nir, vert_lower_resource, nir_metadata_control_flow, NULL);
   nir_lower_system_values(nir);
   dynidx_lower(nir, true);
   agx3c_lower_const_arrays(nir);
   nir_lower_io(nir, nir_var_shader_in | nir_var_shader_out, type_size_vec4, 0);
   nir_lower_io_to_scalar(nir, nir_var_shader_in | nir_var_shader_out, NULL, NULL);
   nir_opt_constant_folding(nir);
   nir_opt_dce(nir);
   nir_validate_shader(nir, "vertex lowered");
   nir_foreach_function_impl(fi, nir)
      nir_foreach_block(block, fi)
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_tex && !(agx3_opts.gg_mask & AGX3_GG_CAPIMPL)) {      /* CAPIMPL2: captured (g4_vtex_*), the back end's vertex texture window */
               snprintf(err, errsz, "unsupported: texture sample in a vertex shader (no capture)");
               ralloc_free(nir);
               return NULL;
            }
            if (instr->type == nir_instr_type_intrinsic) {
               nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
               if (in->intrinsic == nir_intrinsic_load_push_constant) {
                  snprintf(err, errsz, "unsupported: push-constant binding in a vertex shader (root constants: not in the binding contract yet, agx3_binding.h)");
                  ralloc_free(nir);
                  return NULL;
               }
               if (in->intrinsic == nir_intrinsic_store_ssbo || in->intrinsic == nir_intrinsic_ssbo_atomic) {
                  snprintf(err, errsz, "unsupported: a vertex shader writing a buffer");
                  ralloc_free(nir);
                  return NULL;
               }
            }
         }
   if (getenv("AGX3C_FRAG_NIR"))
      nir_print_shader(nir, stderr);
   return nir;
}

static bool parse_vabi(const char *arg, unsigned *loc, unsigned *comp, unsigned *reg)
{
   return sscanf(arg, "%u.%u=%u", loc, comp, reg) == 3;
}

int agx3c_vert_main(int argc, char **argv)
{
   const char *spv = NULL, *out = NULL, *name = NULL;
   memset(&agx3_vabi, 0, sizeof agx3_vabi);
   for (int i = 2; i < argc; i++) {
      if (!strcmp(argv[i], "--out") && i + 1 < argc)
         out = argv[++i];
      else if (!strcmp(argv[i], "--name") && i + 1 < argc)
         name = argv[++i];
      else if (!strcmp(argv[i], "--vin") && i + 1 < argc) {
         unsigned l, c, r;
         if (!parse_vabi(argv[++i], &l, &c, &r) || agx3_vabi.nin == 64)
            return 2;
         agx3_vabi.in[agx3_vabi.nin].loc = l, agx3_vabi.in[agx3_vabi.nin].comp = c, agx3_vabi.in[agx3_vabi.nin++].reg = r;
      } else if (!strcmp(argv[i], "--vout") && i + 1 < argc) {
         unsigned l, c, r;
         if (!parse_vabi(argv[++i], &l, &c, &r) || agx3_vabi.nout == 48)
            return 2;
         agx3_vabi.out[agx3_vabi.nout].loc = l, agx3_vabi.out[agx3_vabi.nout].comp = c, agx3_vabi.out[agx3_vabi.nout++].reg = r;
      } else if (argv[i][0] != '-')
         spv = argv[i];
      else {
         fprintf(stderr, "vertex: unknown switch %s\n", argv[i]);
         return 2;
      }
   }
   if (!spv) {
      fprintf(stderr, "usage: agx3c vertex FILE.spv --vin L.C=R ... --vout L.C=R ... [--name X] [--out DIR]\n");
      return 2;
   }
   char nbuf[256];
   if (!name) {
      const char *b = strrchr(spv, '/');
      snprintf(nbuf, sizeof nbuf, "%s", b ? b + 1 : spv);
      char *dot = strrchr(nbuf, '.');
      if (dot)
         *dot = 0;
      name = nbuf;
   }
   char err[512];
   nir_shader *s = vert_spirv_to_nir(spv, err, sizeof err);
   if (!s) {
      fprintf(stderr, "%s: error: %s\n", name, err);
      return 1;
   }
   if (!agx3c_run_pipeline(s, false)) {
      fprintf(stderr, "%s: error: NIR pipeline failed\n", name);
      return 1;
   }
   if (getenv("AGX3C_FRAG_NIR2"))
      nir_print_shader(s, stderr);
   struct agx3_func fn;
   struct agx3_shader_info info;
   agx3_func_init(&fn);
   agx3_opts.no_spill = true;
   agx3_opts.no_near_hint = true;
   if (!agx3_compile_shader(s, &fn, &info, err, sizeof err)) {
      fprintf(stderr, "%s: error: %s\n", name, err);
      agx3_func_free(&fn);
      ralloc_free(s);
      return 1;
   }
   char hdr[512];
   snprintf(hdr, sizeof hdr, "; agx3c vertex %s: BODY of a vertex program (attribute registers and output registers pinned to the base capture's); no end, no output block\n; nothing in this listing has run on hardware\n", name);
   if (out) {
      char path[1024];
      mkdir(out, 0777);
      snprintf(path, sizeof path, "%s/%s.vs.agx3s", out, name);
      FILE *f = fopen(path, "w");
      if (!f) {
         perror(path);
         return 1;
      }
      agx3_print_func(f, &fn, hdr);
      fclose(f);
      snprintf(path, sizeof path, "%s/%s.vs.info.json", out, name);
      f = fopen(path, "w");
      if (!f) {
         perror(path);
         return 1;
      }
      fprintf(f, "{\n \"name\": ");
      jstr(f, name);
      fprintf(f, ",\n \"num_gprs\": %u,\n \"ninstr\": %u,\n \"nbuf\": %u,\n \"inputs\": [", info.num_gprs, info.ninstr, info.nbuf);
      for (unsigned k = 0; k < agx3_vinfo.nin; k++)
         fprintf(f, "%s{\"loc\": %u, \"comp\": %u}", k ? ", " : "", agx3_vinfo.in_loc[k], agx3_vinfo.in_comp[k]);
      fprintf(f, "],\n \"outputs\": [");
      for (unsigned k = 0; k < agx3_vinfo.nout; k++)
         fprintf(f, "%s{\"loc\": %u, \"comp\": %u}", k ? ", " : "", agx3_vinfo.out_loc[k], agx3_vinfo.out_comp[k]);
      fprintf(f, "]\n}\n");
      fclose(f);
   }
   printf("%s: ok, %u instructions (body), %u registers\n", name, info.ninstr, info.num_gprs);
   agx3_func_free(&fn);
   ralloc_free(s);
   return 0;
}
