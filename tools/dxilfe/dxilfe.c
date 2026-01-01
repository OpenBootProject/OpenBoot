// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dxilfe: DXIL container -> SPIR-V (dxil-spirv) -> NIR (Mesa spirv_to_nir), print the result.
 *
 *   dxilfe [--spv OUT.spv] [--raw] [--stats] [--uav-base N] FILE.cso
 *
 * stdout: the NIR after the lowering that a back end would expect (derefs gone for in/out/ubo/ssbo/shared,
 * system values lowered, variables in SSA).  --raw prints NIR straight out of spirv_to_nir instead.
 * --stats prints one line per distinct instruction kind ("alu <op>", "intrinsic <name>", "tex <op>", "other <type>")
 * with the count, sorted by name, after the listing (used for the op coverage table).
 * Host feasibility prototype; no GPU code here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dxil_spirv_c.h"
#include "nir.h"
#include "nir_builder.h"
#include "nir_spirv.h"
#ifdef DXILFE_BACKEND
/* optional: hand the NIR to the agx3c back end (tools/agx3c/be, a development stream) and print its listing */
#include "agx3_ir.h"
bool agx3c_run_pipeline(nir_shader *nir, bool verbose);
void agx3_func_init(struct agx3_func *f);
void agx3_func_free(struct agx3_func *f);
void agx3_print_func(FILE *f, const struct agx3_func *fn, const char *header);
#endif

static const nir_shader_compiler_options fe_options = {
   .lower_fdiv = true,
   .lower_fsat = true,
   .lower_flrp32 = true,
   .lower_fpow = true,
   .lower_fmod = true,
   .lower_bitfield_extract = true,
   .lower_bitfield_insert = true,
   .lower_bit_count = true,
   .lower_find_lsb = true,
   .lower_ifind_msb = true,
   .lower_ufind_msb = true,
   .lower_isign = true,
   .lower_fsign = true,
   .lower_extract_byte = true,
   .lower_extract_word = true,
   .lower_insert_byte = true,
   .lower_insert_word = true,
   .lower_int64_options = ~0,
   .lower_doubles_options = ~0,
   .support_16bit_alu = false,
   .max_unroll_iterations = 0,
};

static unsigned io_size(const struct glsl_type *t, bool bindless) { return glsl_count_attribute_slots(t, false); }

static void *slurp(const char *path, size_t *len)
{
   FILE *f = fopen(path, "rb");
   if (!f) { perror(path); return NULL; }
   fseek(f, 0, SEEK_END);
   long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   void *p = malloc(n ? n : 1);
   if (fread(p, 1, n, f) != (size_t)n) { fclose(f); free(p); return NULL; }
   fclose(f);
   *len = n;
   return p;
}

/* Binding model of the prototype: Vulkan set = D3D register space, binding = register index;
 * structured / raw buffers become SSBOs (so the back end sees load_ssbo / store_ssbo).
 * The real UMD replaces this with the root-signature -> descriptor layout of the driver. */
static unsigned g_uav_base;   /* --uav-base N: UAV binding = register index + N (SRVs keep register index); for the agx3c slot convention */

static bool is_rawish(dxil_spv_resource_kind k)
{
   return k == DXIL_SPV_RESOURCE_KIND_STRUCTURED_BUFFER || k == DXIL_SPV_RESOURCE_KIND_RAW_BUFFER;
}
static dxil_spv_bool remap_srv(void *u, const dxil_spv_d3d_binding *b, dxil_spv_srv_vulkan_binding *v)
{
   memset(v, 0, sizeof *v);
   v->buffer_binding.set = b->register_space;
   v->buffer_binding.binding = b->register_index;
   if (is_rawish(b->kind)) v->buffer_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_SSBO;
   v->offset_binding.set = 15;
   return DXIL_SPV_TRUE;
}
static dxil_spv_bool remap_uav(void *u, const dxil_spv_uav_d3d_binding *b, dxil_spv_uav_vulkan_binding *v)
{
   memset(v, 0, sizeof *v);
   v->buffer_binding.set = b->d3d_binding.register_space;
   v->buffer_binding.binding = b->d3d_binding.register_index + g_uav_base;
   if (is_rawish(b->d3d_binding.kind)) v->buffer_binding.descriptor_type = DXIL_SPV_VULKAN_DESCRIPTOR_TYPE_SSBO;
   v->counter_binding.set = b->d3d_binding.register_space;
   v->counter_binding.binding = b->d3d_binding.register_index + 1000;
   v->offset_binding.set = 15;
   return DXIL_SPV_TRUE;
}
static dxil_spv_bool remap_sampler(void *u, const dxil_spv_d3d_binding *b, dxil_spv_vulkan_binding *v)
{
   memset(v, 0, sizeof *v);
   v->set = b->register_space;
   v->binding = b->register_index;
   return DXIL_SPV_TRUE;
}
static dxil_spv_bool remap_cbv(void *u, const dxil_spv_d3d_binding *b, dxil_spv_cbv_vulkan_binding *v)
{
   memset(v, 0, sizeof *v);
   v->vulkan.uniform_binding.set = b->register_space;
   v->vulkan.uniform_binding.binding = b->register_index;
   return DXIL_SPV_TRUE;
}

/* Prototype binding model: Vulkan resource handles -> (binding, 0) pairs, base ids -> 0 (same as agx3c_spirv.c). */
static bool lower_resource(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   switch (in->intrinsic) {
   case nir_intrinsic_vulkan_resource_index:
      b->cursor = nir_before_instr(&in->instr);
      nir_def_replace(&in->def, nir_imm_ivec2(b, nir_intrinsic_binding(in), 0));
      return true;
   case nir_intrinsic_load_vulkan_descriptor:
      nir_def_replace(&in->def, in->src[0].ssa);
      return true;
   case nir_intrinsic_load_base_global_invocation_id:
   case nir_intrinsic_load_base_workgroup_id:
      b->cursor = nir_before_instr(&in->instr);
      nir_def_replace(&in->def, nir_imm_zero(b, in->def.num_components, in->def.bit_size));
      return true;
   default:
      return false;
   }
}

static void on_log(void *ud, dxil_spv_log_level lvl, const char *msg)
{
   (void)ud; (void)lvl;
   fprintf(stderr, "dxil-spirv: %s", msg);
}

static mesa_shader_stage map_stage(dxil_spv_shader_stage s)
{
   switch (s) {
   case DXIL_SPV_STAGE_VERTEX: return MESA_SHADER_VERTEX;
   case DXIL_SPV_STAGE_HULL: return MESA_SHADER_TESS_CTRL;
   case DXIL_SPV_STAGE_DOMAIN: return MESA_SHADER_TESS_EVAL;
   case DXIL_SPV_STAGE_GEOMETRY: return MESA_SHADER_GEOMETRY;
   case DXIL_SPV_STAGE_PIXEL: return MESA_SHADER_FRAGMENT;
   case DXIL_SPV_STAGE_COMPUTE: return MESA_SHADER_COMPUTE;
   default: return MESA_SHADER_NONE;
   }
}

/* ---- stats ---- */
struct stat_ent { char name[96]; unsigned n; };
static struct stat_ent g_stats[512];
static unsigned g_nstats;

static const char *texop_name(nir_texop op)
{
   switch (op) {
#define T(x) case nir_texop_##x: return #x;
   T(tex) T(txb) T(txl) T(txd) T(txf) T(txf_ms) T(txs) T(lod) T(tg4) T(query_levels) T(texture_samples) T(samples_identical) T(txf_ms_fb) T(txf_ms_mcs_intel) T(fragment_fetch_amd) T(fragment_mask_fetch_amd) T(descriptor_amd) T(sampler_descriptor_amd) T(image_min_lod_agx) T(has_custom_border_color_agx) T(custom_border_color_agx) T(lod_bias)
#undef T
   default: return "other";
   }
}

static void bump(const char *kind, const char *name)
{
   char key[96];
   snprintf(key, sizeof key, "%s %s", kind, name);
   for (unsigned i = 0; i < g_nstats; i++)
      if (!strcmp(g_stats[i].name, key)) { g_stats[i].n++; return; }
   if (g_nstats < 512) { strcpy(g_stats[g_nstats].name, key); g_stats[g_nstats++].n = 1; }
}

static int cmp_stat(const void *a, const void *b) { return strcmp(((const struct stat_ent *)a)->name, ((const struct stat_ent *)b)->name); }

static void collect(nir_shader *nir)
{
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            switch (instr->type) {
            case nir_instr_type_alu: bump("alu", nir_op_infos[nir_instr_as_alu(instr)->op].name); break;
            case nir_instr_type_intrinsic: bump("intrinsic", nir_intrinsic_infos[nir_instr_as_intrinsic(instr)->intrinsic].name); break;
            case nir_instr_type_tex: bump("tex", texop_name(nir_instr_as_tex(instr)->op)); break;
            case nir_instr_type_deref: bump("other", "deref"); break;
            case nir_instr_type_load_const: bump("other", "load_const"); break;
            case nir_instr_type_undef: bump("other", "undef"); break;
            case nir_instr_type_phi: bump("other", "phi"); break;
            case nir_instr_type_jump: bump("other", "jump"); break;
            case nir_instr_type_call: bump("other", "call"); break;
            default: bump("other", "misc"); break;
            }
         }
      }
   }
}

int main(int argc, char **argv)
{
   const char *in = NULL, *spv_out = NULL;
   bool raw = false, stats = false;
   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--spv") && i + 1 < argc) spv_out = argv[++i];
      else if (!strcmp(argv[i], "--uav-base") && i + 1 < argc) g_uav_base = atoi(argv[++i]);
      else if (!strcmp(argv[i], "--raw")) raw = true;
      else if (!strcmp(argv[i], "--stats")) stats = true;
      else in = argv[i];
   }
   if (!in) { fprintf(stderr, "usage: dxilfe [--spv OUT.spv] [--raw] [--stats] [--uav-base N] FILE.cso\n"); return 2; }

   size_t len;
   void *dxil = slurp(in, &len);
   if (!dxil) return 1;

   glsl_type_singleton_init_or_ref();

   /* ---- stage 1: DXIL -> SPIR-V ---- */
   dxil_spv_set_thread_log_callback(on_log, NULL);
   dxil_spv_begin_thread_allocator_context();
   dxil_spv_parsed_blob blob;
   if (dxil_spv_parse_dxil_blob(dxil, len, &blob) != DXIL_SPV_SUCCESS) { fprintf(stderr, "%s: not a DXIL container\n", in); return 1; }
   dxil_spv_shader_stage dstage = dxil_spv_parsed_blob_get_shader_stage(blob);
   dxil_spv_converter conv;
   if (dxil_spv_create_converter(blob, &conv) != DXIL_SPV_SUCCESS) { fprintf(stderr, "create_converter failed\n"); return 1; }
   dxil_spv_converter_set_srv_remapper(conv, remap_srv, NULL);
   dxil_spv_converter_set_uav_remapper(conv, remap_uav, NULL);
   dxil_spv_converter_set_sampler_remapper(conv, remap_sampler, NULL);
   dxil_spv_converter_set_cbv_remapper(conv, remap_cbv, NULL);
   {
      /* our SSBO access is byte-addressed with any alignment: no per-descriptor offset emulation */
      dxil_spv_option_ssbo_alignment al = { { DXIL_SPV_OPTION_SSBO_ALIGNMENT }, 1 };
      dxil_spv_converter_add_option(conv, &al.base);
   }
   if (dxil_spv_converter_run(conv) != DXIL_SPV_SUCCESS) { fprintf(stderr, "converter_run failed\n"); return 1; }
   dxil_spv_compiled_spirv spv;
   if (dxil_spv_converter_get_compiled_spirv(conv, &spv) != DXIL_SPV_SUCCESS) { fprintf(stderr, "get_compiled_spirv failed\n"); return 1; }
   const char *entry = "main";
   dxil_spv_converter_get_compiled_entry_point(conv, &entry);
   printf("// %s: DXIL %zu bytes -> SPIR-V %zu bytes, stage %d, entry %s\n", in, len, spv.size, (int)dstage, entry);
   if (spv_out) {
      FILE *f = fopen(spv_out, "wb");
      if (!f || fwrite(spv.data, 1, spv.size, f) != spv.size) { perror(spv_out); return 1; }
      fclose(f);
   }

   /* ---- stage 2: SPIR-V -> NIR ---- */
   mesa_shader_stage st = map_stage(dstage);
   if (st == MESA_SHADER_NONE) { fprintf(stderr, "stage %d unsupported by the prototype\n", (int)dstage); return 1; }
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
   nir_shader *nir = spirv_to_nir(spv.data, spv.size / 4, NULL, st, entry, &so, &fe_options);
   if (!nir) { fprintf(stderr, "spirv_to_nir failed\n"); return 1; }
   nir_validate_shader(nir, "spirv_to_nir");

   if (!raw) {
      nir_lower_variable_initializers(nir, nir_var_function_temp);
      nir_lower_returns(nir);
      nir_inline_functions(nir);
      nir_remove_non_entrypoints(nir);
      nir_opt_deref(nir);
      nir_lower_io_vars_to_temporaries(nir, nir_shader_get_entrypoint(nir), nir_var_shader_out);
      nir_lower_global_vars_to_local(nir);
      nir_split_var_copies(nir);
      nir_lower_var_copies(nir);
      nir_lower_vars_to_ssa(nir);
      nir_lower_vars_to_explicit_types(nir, nir_var_mem_shared, glsl_get_natural_size_align_bytes);
      nir_lower_explicit_io(nir, nir_var_mem_ubo | nir_var_mem_ssbo, nir_address_format_32bit_index_offset);
      nir_lower_explicit_io(nir, nir_var_mem_shared, nir_address_format_32bit_offset);
      nir_lower_explicit_io(nir, nir_var_mem_push_const, nir_address_format_32bit_offset);
      nir_lower_io(nir, nir_var_shader_in | nir_var_shader_out, io_size, nir_lower_io_lower_64bit_to_32 | nir_lower_io_use_interpolated_input_intrinsics);
      nir_lower_io_to_scalar(nir, nir_var_shader_in | nir_var_shader_out, NULL, NULL);
      nir_lower_system_values(nir);
      nir_shader_intrinsics_pass(nir, lower_resource, nir_metadata_control_flow, NULL);
      nir_lower_alu_to_scalar(nir, NULL, NULL);
      for (int pass = 0; pass < 3; pass++) {
         nir_opt_copy_prop_vars(nir);
         nir_opt_dead_write_vars(nir);
         nir_lower_vars_to_ssa(nir);
         nir_opt_algebraic(nir);
         nir_opt_constant_folding(nir);
         nir_opt_undef(nir);
         nir_opt_shrink_vectors(nir, false);
         nir_opt_copy_prop(nir);
         nir_opt_cse(nir);
         nir_opt_dce(nir);
      }
      nir_opt_constant_folding(nir);
      nir_opt_copy_prop_vars(nir);
      nir_opt_dead_write_vars(nir);
      nir_opt_cse(nir);
      nir_opt_dce(nir);
      nir_validate_shader(nir, "lowered");
   }
   nir_print_shader(nir, stdout);
#ifdef DXILFE_BACKEND
   if (!raw) {
      if (!agx3c_run_pipeline(nir, false)) { fprintf(stderr, "agx3c NIR pipeline failed\n"); return 1; }
      struct agx3_func fn;
      struct agx3_shader_info info;
      char err[512];
      agx3_func_init(&fn);
      if (!agx3_compile_shader(nir, &fn, &info, err, sizeof err))
         printf("// BACKEND: refused: %s\n", err);
      else {
         char hdr[128];
         snprintf(hdr, sizeof hdr, "; agx3c back end: nbuf=%u tgmem=%u gprs=%u ninstr=%u\n", info.nbuf, info.tgmem_bytes, info.num_gprs, info.ninstr);
         agx3_print_func(stdout, &fn, hdr);
      }
      agx3_func_free(&fn);
   }
#endif
   if (stats) {
      collect(nir);
      qsort(g_stats, g_nstats, sizeof g_stats[0], cmp_stat);
      printf("// ---- instruction kinds ----\n");
      for (unsigned i = 0; i < g_nstats; i++)
         printf("// %-40s %u\n", g_stats[i].name, g_stats[i].n);
   }
   dxil_spv_converter_free(conv);
   dxil_spv_parsed_blob_free(blob);
   dxil_spv_end_thread_allocator_context();
   ralloc_free(nir);
   glsl_type_singleton_decref();
   free(dxil);
   return 0;
}
