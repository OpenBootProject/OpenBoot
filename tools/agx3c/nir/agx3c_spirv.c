// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S0 (optional ): SPIR-V -> NIR with this Mesa build's spirv_to_nir, lowered to the
 * same ssbo form the nir_builder kernels have (load_ssbo/store_ssbo with constant binding index,
 * load_global_invocation_id), so the stage-1 pipeline and the evaluator apply unchanged. */
#include <stdio.h>
#include <stdlib.h>
#include "nir.h"
#include "nir_builder.h"
#include "nir_spirv.h"
#include "agx3c_kernels.h"

/* Vulkan resource handles for the 32bit_index_offset format are vec2(index, offset). The
 * descriptor set / binding is mapped straight to the buffer slot: slot = binding. */
static bool lower_resource(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   switch (in->intrinsic) {
   case nir_intrinsic_vulkan_resource_index: {
      b->cursor = nir_before_instr(&in->instr);
      nir_def *v = nir_imm_ivec2(b, nir_intrinsic_binding(in), 0);
      nir_def_replace(&in->def, v);
      return true;
   }
   case nir_intrinsic_load_vulkan_descriptor:
      nir_def_replace(&in->def, in->src[0].ssa);
      return true;
   default:
      return false;
   }
}

/* the dispatch base is always 0 (no vkCmdDispatchBase / glDispatchComputeGroupSizeARB): fold the base ids so that gl_GlobalInvocationID is the plain thread id */
static bool lower_base(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_base_global_invocation_id && in->intrinsic != nir_intrinsic_load_base_workgroup_id)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_imm_zero(b, in->def.num_components, in->def.bit_size));
   return true;
}

nir_shader *agx3c_spirv_to_nir(const char *path)
{
   FILE *f = fopen(path, "rb");
   if (!f) { perror(path); return NULL; }
   fseek(f, 0, SEEK_END);
   long len = ftell(f);
   fseek(f, 0, SEEK_SET);
   uint32_t *words = malloc(len);
   if (fread(words, 1, len, f) != (size_t)len || len % 4) { fclose(f); free(words); return NULL; }
   fclose(f);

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
   nir_shader *nir = spirv_to_nir(words, len / 4, NULL, MESA_SHADER_COMPUTE, "main", &so,
                                  &agx3c_nir_options);
   free(words);
   if (!nir) {
      fprintf(stderr, "%s: spirv_to_nir failed\n", path);
      return NULL;
   }
   nir_validate_shader(nir, "spirv_to_nir");
   nir_lower_variable_initializers(nir, nir_var_function_temp);
   nir_lower_returns(nir);
   nir_inline_functions(nir);
   nir_remove_non_entrypoints(nir);
   nir_opt_deref(nir);
   nir_lower_vars_to_ssa(nir);
   nir_lower_explicit_io(nir, nir_var_mem_ssbo, nir_address_format_32bit_index_offset);
   nir_lower_explicit_io(nir, nir_var_mem_push_const, nir_address_format_32bit_offset);        /* S7: layout(push_constant) -> load_push_constant, the kernel arguments */
   nir_shader_intrinsics_pass(nir, lower_resource, nir_metadata_control_flow, NULL);
   nir_lower_system_values(nir);
   nir_shader_intrinsics_pass(nir, lower_base, nir_metadata_control_flow, NULL);
   nir_remove_dead_variables(nir, nir_var_function_temp | nir_var_shader_in | nir_var_system_value, NULL);
   nir_opt_constant_folding(nir);
   nir_opt_dce(nir);
   nir_validate_shader(nir, "spirv lowered to ssbo form");
   return nir;
}
