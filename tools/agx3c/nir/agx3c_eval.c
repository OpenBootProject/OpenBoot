// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S0: a NIR evaluator for whole kernels (oracle B for the structured-control-flow
 * kernels), and the NIR constant-folding oracle (oracle B for the straight-line ones).
 *
 * NIR has no whole-shader evaluator in tree (only nir_eval_const_opcode for single ALU ops),
 * so this walks the structured control flow of one invocation, evaluating ALU ops with
 * nir_eval_const_opcode and memory/id intrinsics itself. Divergence is not modelled: each
 * lane runs on its own, which is what the hardware lane masks have to be equivalent to.
 *
 * Float model: denormal inputs of fadd/fmul/ffma are flushed before the NIR evaluator runs
 * (same function as the C references), execution mode 0.
 */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "nir.h"
#include "nir_builder.h"
#include "nir_constant_expressions.h"
#include "agx3c_kernels.h"
#include "agx3c_ref_float.h"
#include "agx3c_eval.h"

#define MAXV NIR_MAX_VEC_COMPONENTS

struct val { nir_const_value c[MAXV]; };

enum status { ST_NORMAL, ST_BREAK, ST_CONTINUE, ST_RETURN, ST_ERROR };

struct ev {
   struct val *vals;
   nir_variable *vars[32];
   struct val varv[32];
   unsigned nvars;
   nir_variable **defvar;      /* deref def index -> variable */
   struct agx3c_bufs *bufs;
   struct agx3c_thread th;
   nir_block *prev;
   unsigned steps;
   char *err;
   size_t errsz;
};

static enum status fail(struct ev *e, const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   if (e->err && !e->err[0])
      vsnprintf(e->err, e->errsz, fmt, ap);
   va_end(ap);
   return ST_ERROR;
}

static struct val *varslot(struct ev *e, nir_variable *v)
{
   for (unsigned i = 0; i < e->nvars; i++)
      if (e->vars[i] == v)
         return &e->varv[i];
   if (e->nvars == 32)
      return NULL;
   e->vars[e->nvars] = v;
   memset(&e->varv[e->nvars], 0, sizeof(struct val));
   return &e->varv[e->nvars++];
}

static bool src_true(struct ev *e, nir_src s)
{
   struct val *v = &e->vals[s.ssa->index];
   return s.ssa->bit_size == 1 ? v->c[0].b : v->c[0].u32 != 0;
}

static enum status do_alu(struct ev *e, nir_alu_instr *alu)
{
   const nir_op_info *info = &nir_op_infos[alu->op];
   nir_const_value src[NIR_ALU_MAX_INPUTS][MAXV];
   nir_const_value *srcp[NIR_ALU_MAX_INPUTS];
   nir_const_value dest[MAXV];
   unsigned bit_size = 0;

   memset(src, 0, sizeof(src));
   memset(dest, 0, sizeof(dest));
   if (!nir_alu_type_get_type_size(info->output_type))
      bit_size = alu->def.bit_size;
   for (unsigned i = 0; i < info->num_inputs; i++) {
      if (bit_size == 0 && !nir_alu_type_get_type_size(info->input_types[i]))
         bit_size = alu->src[i].src.ssa->bit_size;
      struct val *sv = &e->vals[alu->src[i].src.ssa->index];
      for (unsigned j = 0; j < nir_ssa_alu_instr_src_components(alu, i); j++)
         src[i][j] = sv->c[alu->src[i].swizzle[j]];
      srcp[i] = src[i];
   }
   if (bit_size == 0)
      bit_size = 32;

   if (alu->op == nir_op_fadd || alu->op == nir_op_fmul || alu->op == nir_op_ffma) {
      if (bit_size != 32)
         return fail(e, "%s: non-32-bit float op", info->name);
      for (unsigned i = 0; i < info->num_inputs; i++)
         for (unsigned j = 0; j < nir_ssa_alu_instr_src_components(alu, i); j++)
            src[i][j].u32 = agx3c_flush32(src[i][j].u32);
   }

   nir_eval_const_opcode(alu->op, dest, NULL, alu->def.num_components, bit_size, srcp, 0);
   memcpy(e->vals[alu->def.index].c, dest, sizeof(dest));
   return ST_NORMAL;
}

static enum status do_intrinsic(struct ev *e, nir_intrinsic_instr *in)
{
   struct val *d = in->def.num_components || in->def.bit_size ? &e->vals[in->def.index] : NULL;
   switch (in->intrinsic) {
   case nir_intrinsic_load_global_invocation_id:
      for (unsigned c = 0; c < 3; c++)
         d->c[c].u32 = e->th.gid[c];
      return ST_NORMAL;
   case nir_intrinsic_load_local_invocation_id:
      for (unsigned c = 0; c < 3; c++)
         d->c[c].u32 = e->th.lid[c];
      return ST_NORMAL;
   case nir_intrinsic_load_workgroup_id:
      for (unsigned c = 0; c < 3; c++)
         d->c[c].u32 = e->th.wg[c];
      return ST_NORMAL;
   case nir_intrinsic_load_local_invocation_index:
      d->c[0].u32 = (e->th.lid[2] * e->th.local[1] + e->th.lid[1]) * e->th.local[0] + e->th.lid[0];
      return ST_NORMAL;
   case nir_intrinsic_load_workgroup_size:
      for (unsigned c = 0; c < 3; c++)
         d->c[c].u32 = e->th.local[c];
      return ST_NORMAL;
   case nir_intrinsic_load_num_workgroups:
      for (unsigned c = 0; c < 3; c++)
         d->c[c].u32 = e->th.grid[c] / e->th.local[c];
      return ST_NORMAL;
   case nir_intrinsic_load_base_global_invocation_id: /* dispatch base is always 0 here */
      d->c[0].u32 = d->c[1].u32 = d->c[2].u32 = 0;
      return ST_NORMAL;
   case nir_intrinsic_barrier:
   case nir_intrinsic_load_shared:
   case nir_intrinsic_store_shared:
      return fail(e, "%s: barriers and shared memory are not modelled by the lane-by-lane evaluator", nir_intrinsic_infos[in->intrinsic].name);
   case nir_intrinsic_load_push_constant: {      /* S6: kernel arguments, 32-bit words at constant byte offsets */
      uint32_t off = e->vals[in->src[0].ssa->index].c[0].u32;
      if (in->def.bit_size != 32 || (off & 3) || !e->bufs->args || off / 4 + in->num_components > 16)
         return fail(e, "load_push_constant offset %u bits %u: unaligned, out of range, or the evaluator has no arguments", off, in->def.bit_size);
      for (unsigned c = 0; c < in->num_components; c++)
         d->c[c].u32 = e->bufs->args[off / 4 + c];
      return ST_NORMAL;
   }
   case nir_intrinsic_load_ssbo: {
      unsigned slot = e->vals[in->src[0].ssa->index].c[0].u32;
      uint32_t off = e->vals[in->src[1].ssa->index].c[0].u32;
      unsigned bs = in->def.bit_size, nb = bs / 8;
      if (slot >= 8 || !e->bufs->buf[slot] || (off % nb) || (off + nb * in->num_components) > 4 * e->bufs->words[slot])
         return fail(e, "load_ssbo slot %u offset %u out of range or unaligned", slot, off);
      if (bs != 8 && bs != 16 && bs != 32)
         return fail(e, "load_ssbo bit size %u", bs);
      const uint8_t *base = (const uint8_t *)e->bufs->buf[slot];
      for (unsigned c = 0; c < in->num_components; c++) {
         uint32_t v = 0;
         memcpy(&v, base + off + nb * c, nb);
         d->c[c].u32 = v;
      }
      return ST_NORMAL;
   }
   case nir_intrinsic_store_ssbo: {
      struct val *data = &e->vals[in->src[0].ssa->index];
      unsigned slot = e->vals[in->src[1].ssa->index].c[0].u32;
      uint32_t off = e->vals[in->src[2].ssa->index].c[0].u32;
      unsigned mask = nir_intrinsic_write_mask(in);
      unsigned n = in->src[0].ssa->num_components, bs = in->src[0].ssa->bit_size, nb = bs / 8;
      if (bs != 8 && bs != 16 && bs != 32)
         return fail(e, "store_ssbo bit size %u", bs);
      if (slot >= 8 || !e->bufs->buf[slot] || (off % nb) || off + nb * n > 4 * e->bufs->words[slot])
         return fail(e, "store_ssbo slot %u offset %u out of range or unaligned (stray write)",
                     slot, off);
      uint8_t *base = (uint8_t *)e->bufs->buf[slot];
      for (unsigned c = 0; c < n; c++)
         if (mask & (1u << c)) {
            uint32_t v = data->c[c].u32;
            memcpy(base + off + nb * c, &v, nb);
         }
      return ST_NORMAL;
   }
   case nir_intrinsic_ssbo_atomic: {
      unsigned slot = e->vals[in->src[0].ssa->index].c[0].u32;
      uint32_t off = e->vals[in->src[1].ssa->index].c[0].u32, v = e->vals[in->src[2].ssa->index].c[0].u32;
      if (slot >= 8 || !e->bufs->buf[slot] || (off & 3) || off / 4 >= e->bufs->words[slot] || in->def.bit_size != 32)
         return fail(e, "ssbo_atomic slot %u offset %u out of range or unaligned", slot, off);
      uint32_t *p = &e->bufs->buf[slot][off / 4], old = *p;
      switch (nir_intrinsic_atomic_op(in)) {
      case nir_atomic_op_iadd: *p = old + v; break;
      case nir_atomic_op_imin: *p = (int32_t)old < (int32_t)v ? old : v; break;
      case nir_atomic_op_umin: *p = old < v ? old : v; break;
      case nir_atomic_op_imax: *p = (int32_t)old > (int32_t)v ? old : v; break;
      case nir_atomic_op_umax: *p = old > v ? old : v; break;
      case nir_atomic_op_iand: *p = old & v; break;
      case nir_atomic_op_ior: *p = old | v; break;
      case nir_atomic_op_ixor: *p = old ^ v; break;
      case nir_atomic_op_xchg: *p = v; break;
      default: return fail(e, "ssbo_atomic op %d", (int)nir_intrinsic_atomic_op(in));
      }
      d->c[0].u32 = old;
      return ST_NORMAL;
   }
   case nir_intrinsic_load_deref: {
      nir_variable *v = e->defvar[in->src[0].ssa->index];
      if (!v || in->num_components != 1)
         return fail(e, "load_deref of something that is not a scalar variable");
      struct val *s = varslot(e, v);
      if (!s)
         return fail(e, "too many variables");
      d->c[0] = s->c[0];
      return ST_NORMAL;
   }
   case nir_intrinsic_store_deref: {
      nir_variable *v = e->defvar[in->src[0].ssa->index];
      if (!v || in->src[1].ssa->num_components != 1)
         return fail(e, "store_deref to something that is not a scalar variable");
      struct val *s = varslot(e, v);
      if (!s)
         return fail(e, "too many variables");
      s->c[0] = e->vals[in->src[1].ssa->index].c[0];
      return ST_NORMAL;
   }
   default:
      return fail(e, "unsupported intrinsic %s", nir_intrinsic_infos[in->intrinsic].name);
   }
}

static enum status exec_list_(struct ev *e, struct exec_list *list);

static enum status do_block(struct ev *e, nir_block *b)
{
   /* phis read in parallel, using the predecessor we came from */
   struct val tmp[16];
   nir_phi_instr *phis[16];
   unsigned np = 0;
   nir_foreach_phi(phi, b) {
      if (np == 16)
         return fail(e, "more than 16 phis in a block");
      bool found = false;
      nir_foreach_phi_src(ps, phi) {
         if (ps->pred == e->prev) {
            tmp[np] = e->vals[ps->src.ssa->index];
            found = true;
            break;
         }
      }
      if (!found)
         return fail(e, "phi without a source for the predecessor we came from");
      phis[np++] = phi;
   }
   for (unsigned i = 0; i < np; i++)
      e->vals[phis[i]->def.index] = tmp[i];

   nir_foreach_instr(instr, b) {
      enum status st = ST_NORMAL;
      switch (instr->type) {
      case nir_instr_type_phi:
         break;
      case nir_instr_type_load_const: {
         nir_load_const_instr *lc = nir_instr_as_load_const(instr);
         memset(&e->vals[lc->def.index], 0, sizeof(struct val));
         memcpy(e->vals[lc->def.index].c, lc->value, lc->def.num_components * sizeof(lc->value[0]));
         break;
      }
      case nir_instr_type_undef:
         memset(&e->vals[nir_instr_as_undef(instr)->def.index], 0, sizeof(struct val));
         break;
      case nir_instr_type_alu:
         st = do_alu(e, nir_instr_as_alu(instr));
         break;
      case nir_instr_type_intrinsic:
         st = do_intrinsic(e, nir_instr_as_intrinsic(instr));
         break;
      case nir_instr_type_deref: {
         nir_deref_instr *d = nir_instr_as_deref(instr);
         if (d->deref_type != nir_deref_type_var)
            return fail(e, "deref of kind %d", d->deref_type);
         e->defvar[d->def.index] = d->var;
         break;
      }
      case nir_instr_type_jump:
         e->prev = b;
         switch (nir_instr_as_jump(instr)->type) {
         case nir_jump_break: return ST_BREAK;
         case nir_jump_continue: return ST_CONTINUE;
         case nir_jump_return: return ST_RETURN;
         default: return fail(e, "unsupported jump");
         }
      default:
         return fail(e, "unsupported instruction type %d", instr->type);
      }
      if (st != ST_NORMAL)
         return st;
   }
   e->prev = b;
   return ST_NORMAL;
}

static enum status exec_list_(struct ev *e, struct exec_list *list)
{
   foreach_list_typed(nir_cf_node, n, node, list) {
      enum status st = ST_NORMAL;
      switch (n->type) {
      case nir_cf_node_block:
         st = do_block(e, nir_cf_node_as_block(n));
         break;
      case nir_cf_node_if: {
         nir_if *nif = nir_cf_node_as_if(n);
         st = exec_list_(e, src_true(e, nif->condition) ? &nif->then_list : &nif->else_list);
         break;
      }
      case nir_cf_node_loop: {
         nir_loop *loop = nir_cf_node_as_loop(n);
         for (;;) {
            if (++e->steps > 100000)
               return fail(e, "loop does not terminate (100000 iterations)");
            st = exec_list_(e, &loop->body);
            if ((st == ST_NORMAL || st == ST_CONTINUE) && nir_loop_has_continue_construct(loop))
               st = exec_list_(e, &loop->continue_list);
            if (st == ST_BREAK) { st = ST_NORMAL; break; }
            if (st == ST_CONTINUE || st == ST_NORMAL) continue;
            break;
         }
         break;
      }
      default:
         return fail(e, "unsupported cf node");
      }
      if (st != ST_NORMAL)
         return st;
   }
   return ST_NORMAL;
}

bool agx3c_nir_eval(nir_shader *nir, struct agx3c_bufs *bufs, uint32_t gid, char *err,
                    size_t errsz)
{
   struct agx3c_thread t = {{gid, 0, 0}, {gid, 0, 0}, {0, 0, 0}, {AGX3C_LANES, 1, 1}, {AGX3C_LANES, 1, 1}};
   return agx3c_nir_eval_thread(nir, bufs, &t, err, errsz);
}

bool agx3c_nir_eval_thread(nir_shader *nir, struct agx3c_bufs *bufs, const struct agx3c_thread *th, char *err,
                           size_t errsz)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_index_ssa_defs(impl);
   struct ev e = {0};
   e.vals = calloc(impl->ssa_alloc + 1, sizeof(struct val));
   e.defvar = calloc(impl->ssa_alloc + 1, sizeof(nir_variable *));
   e.bufs = bufs;
   e.th = *th;
   e.err = err;
   e.errsz = errsz;
   if (err)
      err[0] = 0;
   enum status st = exec_list_(&e, &impl->body);
   free(e.vals);
   free(e.defvar);
   return st != ST_ERROR;
}

/* ---- constant-folding oracle (design 7.3 step 3) --------------------------------------- */

static nir_def *imm_for(nir_builder *b, nir_def *like, uint32_t v)
{
   return nir_imm_intN_t(b, v, like->bit_size);
}

/* Replace the id and memory-load intrinsics of a straight-line kernel by constants for one
 * lane, fold, and read the stores back. Returns false (err set) if anything stays non-constant. */
bool agx3c_nir_fold_lane(const nir_shader *orig, struct agx3c_bufs *bufs, uint32_t gid,
                         char *err, size_t errsz)
{
   nir_shader *s = nir_shader_clone(NULL, orig);
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   s->info.float_controls_execution_mode = FLOAT_CONTROLS_DENORM_FLUSH_TO_ZERO_FP32;
   bool ok = true;
   err[0] = 0;

   for (unsigned round = 0; round < 8; round++) {
      bool changed = false;
      nir_foreach_block(blk, impl) {
         nir_foreach_instr_safe(instr, blk) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            nir_builder b = nir_builder_at(nir_before_instr(instr));
            if (in->intrinsic == nir_intrinsic_load_global_invocation_id) {
               nir_def *v = nir_imm_ivec3(&b, gid, 0, 0);
               nir_def_replace(&in->def, v);
               changed = true;
            } else if (in->intrinsic == nir_intrinsic_load_base_global_invocation_id) {
               nir_def_replace(&in->def, nir_imm_ivec3(&b, 0, 0, 0));
               changed = true;
            } else if (in->intrinsic == nir_intrinsic_load_ssbo &&
                       nir_src_is_const(in->src[0]) && nir_src_is_const(in->src[1])) {
               unsigned slot = nir_src_as_uint(in->src[0]);
               uint32_t off = nir_src_as_uint(in->src[1]);
               if (slot >= 8 || !bufs->buf[slot] || (off & 3) || in->num_components != 1 ||
                   off / 4 >= bufs->words[slot]) {
                  snprintf(err, errsz, "fold: load slot %u off %u out of range", slot, off);
                  ok = false;
                  goto out;
               }
               nir_def *v = imm_for(&b, &in->def, bufs->buf[slot][off / 4]);
               nir_def_replace(&in->def, v);
               changed = true;
            }
         }
      }
      changed |= nir_opt_constant_folding(s);
      if (!changed)
         break;
   }
   nir_foreach_block(blk, impl) {
      nir_foreach_instr(instr, blk) {
         if (instr->type == nir_instr_type_intrinsic) {
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_store_ssbo) {
               snprintf(err, errsz, "fold: %s not folded", nir_intrinsic_infos[in->intrinsic].name);
               ok = false;
               goto out;
            }
            if (!nir_src_is_const(in->src[0]) || !nir_src_is_const(in->src[1]) ||
                !nir_src_is_const(in->src[2])) {
               snprintf(err, errsz, "fold: store operands did not fold to constants");
               ok = false;
               goto out;
            }
            unsigned slot = nir_src_as_uint(in->src[1]);
            uint32_t off = nir_src_as_uint(in->src[2]);
            if (slot >= 8 || !bufs->buf[slot] || (off & 3) || off / 4 >= bufs->words[slot]) {
               snprintf(err, errsz, "fold: stray store slot %u off %u", slot, off);
               ok = false;
               goto out;
            }
            bufs->buf[slot][off / 4] = nir_src_as_uint(in->src[0]);
         } else if (instr->type == nir_instr_type_jump || instr->type == nir_instr_type_phi) {
            snprintf(err, errsz, "fold: kernel is not straight-line");
            ok = false;
            goto out;
         }
      }
   }
out:
   ralloc_free(s);
   return ok;
}
