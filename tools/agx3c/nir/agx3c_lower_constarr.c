// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c (gaps item 1): dynamic indexing of a constant array that lives in a local variable becomes a select chain.
 *
 * HLSL `static const float4 P[3] = {...}; P[SV_VertexID]` arrives from dxil-spirv as a float[12] local with a constant initializer and loads at `(vid << 2) + j`. Apple's compiler
 * turns the same Metal source (vs_full, code 0xc2720a4b7c8e) into a chain of `isel` instructions on the vertex id (op12320 / op12324, constants preloaded in uniform registers), not into memory
 * loads: a vertex shader has no stack and no capture reads a constant table from memory. The index is split as (x * stride) + j (shift or multiply by a constant, plus a constant) when it has that
 * shape, so each load selects among the elements j, j + stride, ... on x (3 elements for the M2 shader) instead of all 12. Out-of-range x selects the last element (D3D12: undefined).
 * Only arrays of 32-bit scalars with a constant initializer; other dynamic accesses are left alone (the back end refuses them). */
#include "nir.h"
#include "nir_builder.h"
#include "util/hash_table.h"
#include "agx3c_kernels.h"

#define MAX_ELEMS 64

static bool split_index(nir_def *idx, nir_def **x, unsigned *stride, unsigned *j)
{
   *x = idx;
   *stride = 1;
   *j = 0;
   nir_scalar s = nir_scalar_resolved(idx, 0);
   if (nir_scalar_is_alu(s) && nir_scalar_alu_op(s) == nir_op_iadd) {
      nir_scalar a = nir_scalar_chase_alu_src(s, 0), b = nir_scalar_chase_alu_src(s, 1);
      if (nir_scalar_is_const(b)) {
         *j = nir_scalar_as_uint(b);
         s = a;
      } else if (nir_scalar_is_const(a)) {
         *j = nir_scalar_as_uint(a);
         s = b;
      } else
         return true;            /* section 15: a sum of two registers is the whole index (x = idx, stride 1, j 0); it used to refuse the table */
      *x = s.def;
   }
   if (nir_scalar_is_alu(s) && nir_scalar_alu_op(s) == nir_op_ishl) {
      nir_scalar sh = nir_scalar_chase_alu_src(s, 1);
      if (nir_scalar_is_const(sh) && nir_scalar_as_uint(sh) < 8) {
         *stride = 1u << nir_scalar_as_uint(sh);
         *x = nir_scalar_chase_alu_src(s, 0).def;
         return *j < *stride;
      }
   } else if (nir_scalar_is_alu(s) && nir_scalar_alu_op(s) == nir_op_imul) {
      nir_scalar k = nir_scalar_chase_alu_src(s, 1);
      if (nir_scalar_is_const(k) && nir_scalar_as_uint(k) > 1 && nir_scalar_as_uint(k) < 256) {
         *stride = nir_scalar_as_uint(k);
         *x = nir_scalar_chase_alu_src(s, 0).def;
         return *j < *stride;
      }
   }
   if (*stride == 1) {            /* no scale found: the whole index, with the constant (if any) folded back in */
      *x = idx;
      *j = 0;
   }
   return true;
}

static bool lower_load(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_deref || in->def.bit_size != 32 || in->def.num_components != 1)
      return false;
   nir_deref_instr *d = nir_src_as_deref(in->src[0]);
   if (!d || d->deref_type != nir_deref_type_array || nir_src_is_const(d->arr.index))
      return false;
   nir_deref_instr *p = nir_deref_instr_parent(d);
   if (!p || p->deref_type != nir_deref_type_var || p->var->data.mode != nir_var_function_temp || !p->var->constant_initializer)
      return false;
   const struct glsl_type *t = p->var->type;
   if (!glsl_type_is_array(t) || !glsl_type_is_scalar(glsl_get_array_element(t)) || glsl_get_bit_size(glsl_get_array_element(t)) != 32)
      return false;
   unsigned n = glsl_get_length(t);
   const nir_constant *ci = p->var->constant_initializer;
   if (n == 0 || n > MAX_ELEMS || ci->num_elements != n)
      return false;
   nir_def *x;
   unsigned stride, j;
   b->cursor = nir_before_instr(&in->instr);
   nir_def *idx = d->arr.index.ssa;
   if (idx->bit_size != 32 || !split_index(idx, &x, &stride, &j))
      return false;
   if (stride > 1 && x->bit_size != 32)
      return false;
   unsigned m = (n - j + stride - 1) / stride;        /* elements j, j + stride, ... below n */
   if (j >= n || m == 0)
      return false;
   uint32_t accbits = ci->elements[j + stride * (m - 1)]->values[0].u32;
   nir_def *acc = nir_imm_int(b, accbits);
   bool acc_const = true;
   for (int k = (int)m - 2; k >= 0; k--) {
      uint32_t vb = ci->elements[j + stride * k]->values[0].u32;
      if (vb == accbits && acc_const)      /* the element equals the default below it: no select */
         continue;
      acc = nir_bcsel(b, nir_ieq_imm(b, x, k), nir_imm_int(b, vb), acc);
      accbits = vb;
      acc_const = false;
   }
   nir_def_replace(&in->def, acc);
   return true;
}

bool agx3c_lower_const_arrays(nir_shader *nir)
{
   return nir_shader_intrinsics_pass(nir, lower_load, nir_metadata_control_flow, NULL);
}

/* section 15 item 2: the compute form. Apple reads a constant table with a dynamic index from memory (oracle corpus O, BicubicHorizontalUpsamplePS / LanczosCS: `lddev R0_R1_R2_R3, ...,
 * U8/8, #0, R0` from a driver-provided constant-data pointer), not through a select chain. In a compute kernel the tables go into ONE constant-data buffer: one more pointer-table slot
 * (block `bind` of load_ubo, after the kernel's own buffers) whose words the UMD copies into the CS buffer's root-constant pool (agx3c_result.const_words / const_data, binding class 6).
 * Each array is placed once (16-byte aligned); a load becomes `load_ubo(bind, base + 4 * min(idx, n - 1))` (the clamp keeps an out-of-range index inside the table, as the select chain did,
 * and the address inside the pool). Arrays that would not fit in AGX3C_CONST_WORDS words, and tables of at most 4 elements per select (the chain is short), keep the select chain. */
struct cbuf {
   unsigned bind, nwords;
   uint32_t *data;
   unsigned cap;
   const nir_variable *var[16];
   unsigned base[16], nvar;
   bool used;
   struct hash_table *ht;
};

static bool lower_load_buf(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct cbuf *cb = data;
   if (in->intrinsic != nir_intrinsic_load_deref || in->def.bit_size != 32 || in->def.num_components != 1)
      return false;
   nir_deref_instr *d = nir_src_as_deref(in->src[0]);
   if (!d || d->deref_type != nir_deref_type_array || nir_src_is_const(d->arr.index))
      return false;
   nir_deref_instr *p = nir_deref_instr_parent(d);
   if (!p || p->deref_type != nir_deref_type_var || p->var->data.mode != nir_var_function_temp || !p->var->constant_initializer)
      return false;
   const struct glsl_type *t = p->var->type;
   if (!glsl_type_is_array(t) || !glsl_type_is_scalar(glsl_get_array_element(t)) || glsl_get_bit_size(glsl_get_array_element(t)) != 32)
      return false;
   unsigned n = glsl_get_length(t);
   const nir_constant *ci = p->var->constant_initializer;
   if (n == 0 || ci->num_elements != n || d->arr.index.ssa->bit_size != 32)
      return false;
   nir_def *x;
   unsigned stride, j;
   if (!split_index(d->arr.index.ssa, &x, &stride, &j) || j >= n || (n - j + stride - 1) / stride <= 4)
      return false;                          /* a short select chain is cheaper than the load */
   unsigned base = ~0u;
   for (unsigned k = 0; k < cb->nvar; k++)
      if (cb->var[k] == p->var)
         base = cb->base[k];
   if (base == ~0u) {
      unsigned at = (cb->nwords + 3) & ~3u;
      if (at + n > cb->cap || cb->nvar >= 16)
         return false;
      for (unsigned k = 0; k < n; k++)
         cb->data[at + k] = ci->elements[k]->values[0].u32;
      cb->var[cb->nvar] = p->var;
      cb->base[cb->nvar++] = base = at;
      cb->nwords = at + n;
   }
   b->cursor = nir_before_instr(&in->instr);
   /* index = x * stride + j: the clamp is on x (one per table access, shared by the components j), and only when the range analysis cannot bound x */
   unsigned lim = (n - 1 - j) / stride;
   if (x->bit_size != 32)
      return false;
   if (!cb->ht)
      cb->ht = _mesa_pointer_hash_table_create(NULL);
   nir_def *xc = nir_unsigned_upper_bound(b->shader, cb->ht, nir_get_scalar(x, 0)) <= lim ? x : nir_umin(b, x, nir_imm_int(b, lim));
   nir_def *off = nir_iadd_imm(b, nir_imul_imm(b, xc, 4 * stride), 4 * (base + j));
   nir_def *v = nir_load_ubo(b, 1, 32, nir_imm_int(b, cb->bind), off, .align_mul = 4, .align_offset = 0, .range_base = 0, .range = 4 * cb->cap);
   nir_def_replace(&in->def, v);
   cb->used = true;
   return true;
}

unsigned agx3c_lower_const_arrays_buf(nir_shader *nir, unsigned bind, uint32_t *data, unsigned cap)
{
   struct cbuf cb = {0};
   cb.bind = bind;
   cb.data = data;
   cb.cap = cap;
   nir_shader_intrinsics_pass(nir, lower_load_buf, nir_metadata_control_flow, &cb);
   if (cb.ht)
      _mesa_hash_table_destroy(cb.ht, NULL);
   return cb.used ? cb.nwords : 0;
}

/* DYNIDX-DECODE scratch: dxilconv's indexable temporaries (`float a[4] = {1, 2, 3, 4}; a[i]`, `x0[4]` with `mov x0[n], l(...)`) arrive as a scalar 32-bit function_temp array that is FILLED BY
 * CONSTANT-INDEX STORES OF CONSTANTS in the entry block and only then read.  Such an array is a constant table: the stores become the variable's constant initializer (and the constant-index
 * loads constants), which agx3c_lower_const_arrays above turns into a select chain (stride aware), and in compute into the constant-data buffer. */
static bool promote_var(nir_shader *ctx_for_c, nir_function_impl *impl, nir_variable *var)
{
   const struct glsl_type *t = var->type;
   if (var->constant_initializer || var->data.mode != nir_var_function_temp || !glsl_type_is_array(t) || !glsl_type_is_scalar(glsl_get_array_element(t)) ||
       glsl_get_bit_size(glsl_get_array_element(t)) != 32)
      return false;
   unsigned n = glsl_get_length(t);
   if (n == 0 || n > 1024)
      return false;
   uint32_t *val = calloc(n, sizeof *val);
   bool *set = calloc(n, sizeof *set);
   bool ok = true, seen_load = false, any_store = false;
   nir_block *start = nir_start_block(impl);
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_intrinsic) {
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_load_deref && in->intrinsic != nir_intrinsic_store_deref &&
                in->intrinsic != nir_intrinsic_copy_deref)
               continue;
            for (unsigned k = 0; k < (in->intrinsic == nir_intrinsic_copy_deref ? 2 : 1); k++) {
               nir_deref_instr *d = nir_src_as_deref(in->src[k]);
               nir_deref_instr *r = d;
               while (r && r->deref_type != nir_deref_type_var)
                  r = nir_deref_instr_parent(r);
               if (!r || r->var != var)
                  continue;
               if (in->intrinsic == nir_intrinsic_copy_deref) { ok = false; continue; }
               if (in->intrinsic == nir_intrinsic_load_deref) { seen_load = true; continue; }
               /* store */
               if (!ok || seen_load || block != start || d->deref_type != nir_deref_type_array || !nir_src_is_const(d->arr.index) ||
                   !nir_src_is_const(in->src[1]) || in->src[1].ssa->bit_size != 32 || in->src[1].ssa->num_components != 1) {
                  ok = false;
                  continue;
               }
               uint64_t i = nir_src_as_uint(d->arr.index);
               if (i >= n) { ok = false; continue; }
               val[i] = nir_src_as_uint(in->src[1]);
               set[i] = true;
               any_store = true;
            }
         }
      }
   }
   if (!ok || !any_store) {
      free(val); free(set);
      return false;
   }
   nir_constant *c = rzalloc(ctx_for_c, nir_constant);
   c->num_elements = n;
   c->elements = ralloc_array(c, nir_constant *, n);
   for (unsigned i = 0; i < n; i++) {
      c->elements[i] = rzalloc(c, nir_constant);
      c->elements[i]->values[0].u32 = val[i];
   }
   var->constant_initializer = c;
   free(val); free(set);
   /* drop the stores, replace constant-index loads by the constants */
   nir_foreach_block(block, impl) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic != nir_intrinsic_load_deref && in->intrinsic != nir_intrinsic_store_deref)
            continue;
         nir_deref_instr *d = nir_src_as_deref(in->src[0]);
         nir_deref_instr *r = d;
         while (r && r->deref_type != nir_deref_type_var)
            r = nir_deref_instr_parent(r);
         if (!r || r->var != var)
            continue;
         if (in->intrinsic == nir_intrinsic_store_deref) {
            nir_instr_remove(instr);
         } else if (d->deref_type == nir_deref_type_array && nir_src_is_const(d->arr.index) && nir_src_as_uint(d->arr.index) < n && in->def.num_components == 1 && in->def.bit_size == 32) {
            nir_builder b = nir_builder_at(nir_before_instr(instr));
            nir_def_replace(&in->def, nir_imm_int(&b, c->elements[nir_src_as_uint(d->arr.index)]->values[0].u32));
         }
      }
   }
   return true;
}

bool agx3c_promote_const_stores(nir_shader *nir)
{
   bool prog = false;
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_foreach_function_temp_variable(var, impl)
      prog |= promote_var(nir, impl, var);
   if (prog)
      nir_progress(true, impl, nir_metadata_control_flow);
   return prog;
}
