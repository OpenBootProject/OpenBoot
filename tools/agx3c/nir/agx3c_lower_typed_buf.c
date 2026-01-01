// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG5SPEC T.1 / T.3 (AGX3C_GG_UAVTEX): typed buffers and size queries of compute shaders, in NIR before isel.
 *
 * T.1 `RWBuffer<T>` / `Buffer<T>` are an imageBuffer / textureBuffer in NIR (Vulkan texel buffers).  Apple's own texture_buffer is a 2-D linear image with a descriptor format we have not
 * decoded, so they are lowered to the raw buffer forms of proven hardware kernels: image_deref_{load,store,atomic,atomic_swap} and txf with dim BUF -> load_ssbo / store_ssbo /
 * ssbo_atomic* on the same compact buffer slot, byte offset = coord * element bytes of the bound view's format (agx3c_key.typed_fmt).  Only 32-bit-per-component formats
 * (R32 / R32G32 / R32G32B32 / R32G32B32A32 x FLOAT / UINT / SINT) are lowered; every other format is refused by name (T.2: the pack is ALU, not modelled).
 * T.3 image_deref_size, txs on a buffer and get_ssbo_size read the SIZE TABLE: one more pointer-table slot (binding class 9), 16 bytes per entry of agx3c_result.binding[]
 * (word 4 * i + c = component c of the size of binding i; word 3 = mip levels), built by the UMD at dispatch.
 * Typed-format key index: SRV t<n> = n (n < 16), UAV u<n> = 16 + n (n < 8). */
#include "agx3c_native.h"
#include "agx3_binding.h"
#include <stdio.h>
#include "nir.h"
#include "nir_builder.h"

struct tctx {
   bool oit;                  /* OITCHAIN: DXGI 30 (R8G8B8A8_UINT) is lowered as one packed 32-bit word */
   bool p8;                   /* set by typed_info: the resource being lowered is such a packed view */
   bool ps;                   /* PSTBUF: a pixel shader: typed buffers by block index (AGX3_PS_UAV_BIND0 + n = u<n>, < 16 = t<n>), formats from ps_fmt, size queries left to PSBUFSZ */
   const unsigned *ps_fmt;
   const struct agx3c_key *key;
   const struct agx3c_result *res;
   unsigned size_slot;
   bool size_used;
   char *err; size_t errsz;
   bool failed;
};

enum { DXGI_RGBA32F = 2, DXGI_RGBA32U = 3, DXGI_RGBA32S = 4, DXGI_RGB32F = 6, DXGI_RGB32U = 7, DXGI_RGB32S = 8, DXGI_RG32F = 16, DXGI_RG32U = 17, DXGI_RG32S = 18,
       DXGI_RGBA8U = 30, DXGI_R32T = 39, DXGI_R32F = 41, DXGI_R32U = 42, DXGI_R32S = 43 };

/* the lowered formats: components of 32 bits and the alpha default of an absent fourth component (1.0f / 1) */
static bool fmt_info(unsigned fmt, unsigned *ncomp, bool *is_float)
{
   switch (fmt) {
   case 0: case DXGI_R32T: *ncomp = 1; *is_float = false; return true;      /* 0 / typeless: one 32-bit word, the type comes from the instruction */
   case DXGI_R32F: *ncomp = 1; *is_float = true; return true;
   case DXGI_R32U: case DXGI_R32S: *ncomp = 1; *is_float = false; return true;
   case DXGI_RG32F: *ncomp = 2; *is_float = true; return true;
   case DXGI_RG32U: case DXGI_RG32S: *ncomp = 2; *is_float = false; return true;
   case DXGI_RGB32F: *ncomp = 3; *is_float = true; return true;
   case DXGI_RGB32U: case DXGI_RGB32S: *ncomp = 3; *is_float = false; return true;
   case DXGI_RGBA32F: *ncomp = 4; *is_float = true; return true;
   case DXGI_RGBA32U: case DXGI_RGBA32S: *ncomp = 4; *is_float = false; return true;
   default: return false;
   }
}

static void fail(struct tctx *t, const char *fmt, unsigned v)
{
   if (!t->failed) snprintf(t->err, t->errsz, fmt, v);
   t->failed = true;
}

/* the entry of agx3c_result.binding[] a NIR resource variable names: buffers (set 0) = class 0 / 1 / 2 by slot, textures (set 1) = class 3 / 4 by index */
static int find_binding(const struct tctx *t, unsigned set, unsigned binding, unsigned *cls, unsigned *reg)
{
   for (unsigned i = 0; i < t->res->nbindings; i++) {
      const struct agx3c_cs_binding *b = &t->res->binding[i];
      /* SRV and UAV textures share one index space (agx3c_dxil.c bind_res), so the index alone names the entry */
      bool hit = set == 0 ? (b->cls <= 2 && b->slot == binding) : (set == 1 && (b->cls == 3 || b->cls == 4) && b->slot == binding);
      if (hit) { *cls = b->cls; *reg = b->reg; return (int)i; }
   }
   return -1;
}

static bool typed_info(struct tctx *t, nir_variable *v, unsigned *ncomp, bool *is_float, nir_def **idx, nir_builder *b)
{
   unsigned cls, reg;
   t->p8 = false;
   if (t->ps) {
      const unsigned bd = v->data.binding;
      const unsigned k = bd >= AGX3_PS_UAV_BIND0 && bd < AGX3_PS_UAV_BIND0 + AGX3_PS_UAV_MAX ? 16 + (bd - AGX3_PS_UAV_BIND0) : bd;
      if (v->data.descriptor_set != 0 || k >= 24 || (k >= 16 && k - 16 >= 8) || (k < 16 && bd >= 16)) { fail(t, "pixel typed buffer %u: no register (PSTBUF serves t0..t15 and u0..u7)", bd); return false; }
      if (k < 16) return false;      /* a typed SRV buffer (Buffer<T>) of a pixel shader keeps its own path (test_buffer_srv): only RWBuffer u0..u7 are lowered here */
      if (t->oit && t->ps_fmt[k] == DXGI_RGBA8U) { *ncomp = 1; *is_float = false; t->p8 = true; *idx = nir_imm_int(b, (int)bd); return true; }
      if (!fmt_info(t->ps_fmt[k], ncomp, is_float)) { fail(t, "typed buffer of format %u: pack / unpack not modelled (GG5SPEC T.2)", t->ps_fmt[k]); return false; }
      *idx = nir_imm_int(b, (int)bd);
      return true;
   }
   int bi = find_binding(t, v->data.descriptor_set, v->data.binding, &cls, &reg);
   if (bi < 0 || cls > 1) { fail(t, "typed buffer %u: no buffer binding (internal)", v->data.binding); return false; }
   unsigned k = cls == 0 ? reg : 16 + reg;
   unsigned fmt = k < 24 ? t->key->typed_fmt[k] : 0;
   if (!fmt_info(fmt, ncomp, is_float)) { fail(t, "typed buffer of format %u: pack / unpack not modelled (GG5SPEC T.2)", fmt); return false; }
   *idx = nir_imm_int(b, (int)v->data.binding);
   return true;
}

/* the size table word of binding `bi`, component `c` (a constant-offset device load of the table slot) */
static nir_def *size_word(struct tctx *t, nir_builder *b, int bi, unsigned c)
{
   t->size_used = true;
   return nir_load_ssbo(b, 1, 32, nir_imm_int(b, (int)t->size_slot), nir_imm_int(b, (int)(16 * (unsigned)bi + 4 * c)), .access = ACCESS_CAN_REORDER, .align_mul = 4, .align_offset = 0);
}

static nir_def *size_vec(struct tctx *t, nir_builder *b, int bi, unsigned n)
{
   nir_def *w[4];
   for (unsigned c = 0; c < n; c++) w[c] = size_word(t, b, bi, c);
   return nir_vec(b, w, n);
}

static nir_def *pad_load(nir_builder *b, nir_def *v, unsigned ncomp, bool is_float, unsigned dst_comps)
{
   nir_def *c[4];
   for (unsigned i = 0; i < dst_comps; i++)
      c[i] = i < ncomp ? nir_channel(b, v, i) : nir_imm_int(b, i == 3 ? (is_float ? 0x3f800000 : 1) : 0);
   return nir_vec(b, c, dst_comps);
}

static bool lower_intr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct tctx *t = data;
   switch (in->intrinsic) {
   case nir_intrinsic_image_deref_load: case nir_intrinsic_image_deref_store: case nir_intrinsic_image_deref_atomic:
   case nir_intrinsic_image_deref_atomic_swap: case nir_intrinsic_image_deref_size:
      break;
   case nir_intrinsic_get_ssbo_size: {
      if (t->ps) return false;      /* PSBUFSZ */
      b->cursor = nir_before_instr(&in->instr);
      nir_scalar sc = nir_scalar_resolved(in->src[0].ssa, 0);
      if (!nir_scalar_is_const(sc)) { fail(t, "get_ssbo_size of an indirect buffer index%u", 0); return false; }
      unsigned slot = nir_scalar_as_uint(sc), cls, reg;
      int bi = find_binding(t, 0, slot, &cls, &reg);
      if (bi < 0) { fail(t, "get_ssbo_size of buffer %u: no binding (internal)", slot); return false; }
      nir_def_replace(&in->def, size_word(t, b, bi, 0));
      return true;
   }
   default:
      return false;
   }
   nir_variable *var = nir_intrinsic_get_var(in, 0);
   if (!var) return false;
   b->cursor = nir_before_instr(&in->instr);
   if (in->intrinsic == nir_intrinsic_image_deref_size) {
      if (t->ps) return false;      /* PSBUFSZ */
      unsigned cls, reg;
      int bi = find_binding(t, var->data.descriptor_set, var->data.binding, &cls, &reg);
      if (bi < 0) { fail(t, "image size of resource %u: no binding (internal)", var->data.binding); return false; }
      nir_def_replace(&in->def, size_vec(t, b, bi, in->def.num_components));
      return true;
   }
   if (nir_intrinsic_image_dim(in) != GLSL_SAMPLER_DIM_BUF) return false;
   unsigned ncomp; bool is_float; nir_def *idx;
   if (!typed_info(t, var, &ncomp, &is_float, &idx, b)) return false;
   nir_def *off = nir_imul_imm(b, nir_channel(b, in->src[1].ssa, 0), 4 * ncomp);
   if (t->p8 && in->intrinsic != nir_intrinsic_image_deref_load && in->intrinsic != nir_intrinsic_image_deref_store) { fail(t, "atomic on a typed buffer of format %u (packed 8-bit)", DXGI_RGBA8U); return false; }
   switch (in->intrinsic) {
   case nir_intrinsic_image_deref_load: {
      nir_def *v = nir_load_ssbo(b, ncomp, 32, idx, off, .access = nir_intrinsic_access(in), .align_mul = 4, .align_offset = 0);
      if (t->p8) {      /* OITCHAIN: R8G8B8A8_UINT, one word, component i = bits 8 * i .. 8 * i + 7 */
         nir_def *c[4];
         for (unsigned i = 0; i < 4; i++) c[i] = nir_ubitfield_extract_imm(b, nir_channel(b, v, 0), 8 * i, 8);
         nir_def_replace(&in->def, nir_vec(b, c, in->def.num_components > 4 ? 4 : in->def.num_components));
         return true;
      }
      nir_def_replace(&in->def, pad_load(b, v, ncomp, is_float, in->def.num_components));
      return true;
   }
   case nir_intrinsic_image_deref_store: {
      nir_def *d = in->src[3].ssa;
      if (t->p8) {      /* OITCHAIN: mask each component to 8 bits, shift into place, or into ONE 32-bit store */
         nir_def *w = nir_imm_int(b, 0);
         for (unsigned i = 0; i < 4 && i < d->num_components; i++)
            w = nir_ior(b, w, nir_ishl_imm(b, nir_iand_imm(b, nir_channel(b, d, i), 0xff), 8 * i));
         nir_store_ssbo(b, w, idx, off, .write_mask = 1, .access = nir_intrinsic_access(in), .align_mul = 4, .align_offset = 0);
         nir_instr_remove(&in->instr);
         return true;
      }
      nir_def *v = ncomp == d->num_components ? d : nir_trim_vector(b, d, ncomp);
      nir_store_ssbo(b, v, idx, off, .write_mask = (1u << ncomp) - 1, .access = nir_intrinsic_access(in), .align_mul = 4, .align_offset = 0);
      nir_instr_remove(&in->instr);
      return true;
   }
   case nir_intrinsic_image_deref_atomic: {
      if (ncomp != 1) { fail(t, "atomic on a typed buffer of %u components", ncomp); return false; }
      nir_def *r = nir_ssbo_atomic(b, in->def.bit_size, idx, off, in->src[3].ssa, .access = nir_intrinsic_access(in), .atomic_op = nir_intrinsic_atomic_op(in));
      nir_def_replace(&in->def, r);
      return true;
   }
   default: {      /* image_deref_atomic_swap */
      if (ncomp != 1) { fail(t, "atomic on a typed buffer of %u components", ncomp); return false; }
      nir_def *r = nir_ssbo_atomic_swap(b, in->def.bit_size, idx, off, in->src[3].ssa, in->src[4].ssa, .access = nir_intrinsic_access(in), .atomic_op = nir_intrinsic_atomic_op(in));
      nir_def_replace(&in->def, r);
      return true;
   }
   }
}

/* Buffer<T> (SRV): txf / txs on a texture buffer */
static bool lower_tex(nir_builder *b, nir_instr *instr, void *data)
{
   struct tctx *t = data;
   if (instr->type != nir_instr_type_tex) return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   if (tex->sampler_dim != GLSL_SAMPLER_DIM_BUF || (tex->op != nir_texop_txf && tex->op != nir_texop_txs)) return false;
   int di = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   if (di < 0) return false;
   nir_variable *var = nir_deref_instr_get_variable(nir_src_as_deref(tex->src[di].src));
   if (!var) return false;
   b->cursor = nir_before_instr(instr);
   if (tex->op == nir_texop_txs) {
      if (t->ps) return false;      /* PSBUFSZ */
      unsigned cls, reg;
      int bi = find_binding(t, var->data.descriptor_set, var->data.binding, &cls, &reg);
      if (bi < 0) { fail(t, "buffer size of resource %u: no binding (internal)", var->data.binding); return false; }
      nir_def_replace(&tex->def, size_word(t, b, bi, 0));
      return true;
   }
   unsigned ncomp; bool is_float; nir_def *idx;
   if (t->ps) return false;      /* PSTBUF: a typed SRV buffer (Buffer<T>) of a pixel shader keeps its own path whatever its register (t16..t99 of test_high_resource_count; t64..t71 are no UAV u0..u7) */
   if (!typed_info(t, var, &ncomp, &is_float, &idx, b)) return false;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   if (ci < 0) return false;
   nir_def *off = nir_imul_imm(b, nir_channel(b, tex->src[ci].src.ssa, 0), 4 * ncomp);
   nir_def *v = nir_load_ssbo(b, ncomp, 32, idx, off, .access = ACCESS_CAN_REORDER, .align_mul = 4, .align_offset = 0);
   nir_def_replace(&tex->def, pad_load(b, v, ncomp, is_float, tex->def.num_components));
   return true;
}

/* Returns false when a refusal was recorded in err.  *size_used: the size table slot `size_slot` is read. */
bool agx3c_lower_typed_buf(nir_shader *s, const struct agx3c_key *key, const struct agx3c_result *res, unsigned size_slot, bool *size_used, char *err, size_t errsz)
{
   struct tctx t = { .key = key, .res = res, .size_slot = size_slot, .err = err, .errsz = errsz };
   nir_shader_intrinsics_pass(s, lower_intr, nir_metadata_control_flow, &t);
   if (!t.failed) nir_shader_instructions_pass(s, lower_tex, nir_metadata_control_flow, &t);
   *size_used = t.size_used;
   return !t.failed;
}

/* PSTBUF (UAVCS P1): the pixel stage.  fmt[24] = the DXGI formats of the bound typed views (t<n> = n, u<n> = 16 + n); a block index is the register itself (SRV < 16) or AGX3_PS_UAV_BIND0 + n (UAV).  The loads / stores
 * become the raw forms the pixel stage already serves (load_ssbo / store_ssbo / ssbo_atomic*, psuav_lower).  Returns false when a refusal was recorded in err. */
bool agx3c_lower_typed_buf_ps(nir_shader *s, const unsigned *fmt, bool oit, char *err, size_t errsz)
{
   struct tctx t = { .ps = true, .oit = oit, .ps_fmt = fmt, .err = err, .errsz = errsz };
   nir_shader_intrinsics_pass(s, lower_intr, nir_metadata_control_flow, &t);
   if (!t.failed) nir_shader_instructions_pass(s, lower_tex, nir_metadata_control_flow, &t);
   return !t.failed;
}
