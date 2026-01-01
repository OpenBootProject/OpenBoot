// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S5: repairs the 1-bit constants that Mesa's nir_opt_if writes into 32-bit boolean positions.
 *
 * nir_opt_if (evaluate_condition_use / propagate_condition_eval, nir_opt_if.c) rewrites a use of an `if` condition inside that if with
 * nir_imm_bool(), which is a 1-bit constant, whatever the bit size of the condition is. After nir_lower_bool_to_int32 every condition is 32 bits wide, so
 * the rewritten source (a `b32csel` or a bitwise op of a nested use of the enclosing condition, or a phi) has a 1-bit constant where it needs a 32-bit
 * one and nir_validate_shader aborts the process ("src_bit_size == nir_alu_type_get_type_size(src_type)", nir_validate.c:265). The S4 fuzzer programs
 * 1044, 1170, 1324, 1384, 1860, 2406, 2450, 2508, 2645, 2937 hit it. The generator emits valid NIR; the order of our pipeline (opt loop after the bool
 * lowering) meets a pass that only supports 1-bit conditions. This pass runs right after nir_opt_if inside the loop and turns every such constant
 * into the 32-bit boolean of the lowering (true = ~0u, false = 0).
 */
#include "nir.h"
#include "nir_builder.h"
#include "agx3c_kernels.h"

static bool is_bool_const1(nir_src *s)
{
   nir_instr *i = nir_def_instr(s->ssa);
   return i->type == nir_instr_type_load_const && s->ssa->bit_size == 1;
}

static void fix_src(nir_src *s, unsigned want, nir_cursor at, bool *progress)
{
   if (!is_bool_const1(s) || want == 1 || want == 0)
      return;
   nir_builder b = nir_builder_at(at);
   bool v = nir_src_as_bool(*s);
   nir_src_rewrite(s, nir_imm_intN_t(&b, v ? ~0ull : 0ull, want));
   *progress = true;
}

bool agx3c_fix_bool_consts(nir_shader *shader)
{
   bool progress = false;
   nir_foreach_function_impl(impl, shader) {
      bool impl_progress = false;
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_alu) {
               nir_alu_instr *alu = nir_instr_as_alu(instr);
               const nir_op_info *info = &nir_op_infos[alu->op];
               for (unsigned i = 0; i < info->num_inputs; i++) {
                  unsigned want = nir_alu_type_get_type_size(info->input_types[i]);
                  if (!want) /* unsized: the instruction's other sources / its destination decide */
                     want = alu->def.bit_size == 1 ? 0 : alu->def.bit_size;
                  fix_src(&alu->src[i].src, want, nir_before_instr(instr), &impl_progress);
               }
            } else if (instr->type == nir_instr_type_phi) {
               nir_phi_instr *phi = nir_instr_as_phi(instr);
               nir_foreach_phi_src(ps, phi)
                  fix_src(&ps->src, phi->def.bit_size, nir_after_block_before_jump(ps->pred), &impl_progress);
            }
         }
      }
      progress |= nir_progress(impl_progress, impl, nir_metadata_control_flow);
   }
   return progress;
}
