// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* nir_builder helpers for the test kernels. */
#ifndef AGX3C_KB_H
#define AGX3C_KB_H
#include "nir.h"
#include "nir_builder.h"
#include "agx3c_kernels.h"

struct kb {
   nir_builder b;
   nir_def *gid;      /* global_invocation_id.x */
   nir_def *byte_off; /* gid * 4 */
};

static inline struct kb kb_begin(const char *name)
{
   struct kb k;
   k.b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &agx3c_nir_options, "%s", name);
   nir_shader *s = k.b.shader;
   s->info.workgroup_size[0] = AGX3C_LANES;
   s->info.workgroup_size[1] = 1;
   s->info.workgroup_size[2] = 1;
   /* float kernels must not be fused or reassociated: the C references are exact */
   k.b.fp_math_ctrl = nir_fp_exact | nir_fp_preserve_signed_zero | nir_fp_preserve_inf |
                      nir_fp_preserve_nan;
   nir_def *id = nir_load_global_invocation_id(&k.b, 32);
   k.gid = nir_channel(&k.b, id, 0);
   k.byte_off = nir_ishl_imm(&k.b, k.gid, 2);
   return k;
}

/* S5: a kernel with its own workgroup size (the dispatch size lives in the registry entry); gid = global_invocation_id.x as before */
static inline struct kb kb_begin_geom(const char *name, unsigned lx, unsigned ly, unsigned lz)
{
   struct kb k = kb_begin(name);
   k.b.shader->info.workgroup_size[0] = lx;
   k.b.shader->info.workgroup_size[1] = ly;
   k.b.shader->info.workgroup_size[2] = lz;
   return k;
}

/* S5: loads / stores of any width and component count; `align` is the align_mul in bytes */
static inline nir_def *kb_ldw(struct kb *k, unsigned slot, nir_def *byte_off, unsigned comps, unsigned bits, unsigned align)
{
   return nir_load_ssbo(&k->b, comps, bits, nir_imm_int(&k->b, slot), byte_off, .align_mul = align);
}

static inline void kb_stw(struct kb *k, unsigned slot, nir_def *byte_off, nir_def *val, unsigned align)
{
   nir_store_ssbo(&k->b, val, nir_imm_int(&k->b, slot), byte_off, .write_mask = (1u << val->num_components) - 1,
                  .align_mul = align);
}

static inline nir_def *kb_ld(struct kb *k, unsigned slot, nir_def *byte_off)
{
   return nir_load_ssbo(&k->b, 1, 32, nir_imm_int(&k->b, slot), byte_off, .align_mul = 4);
}

static inline void kb_st(struct kb *k, unsigned slot, nir_def *byte_off, nir_def *val)
{
   nir_store_ssbo(&k->b, val, nir_imm_int(&k->b, slot), byte_off, .write_mask = 1,
                  .align_mul = 4);
}

/* local scalar uint variable (merged into SSA phis by nir_lower_vars_to_ssa) */
static inline nir_variable *kb_var(struct kb *k, const char *name)
{
   return nir_local_variable_create(k->b.impl, glsl_uint_type(), name);
}

static inline nir_shader *kb_finish(struct kb *k)
{
   nir_shader *s = k->b.shader;
   nir_validate_shader(s, "kb_finish");
   return s;
}
#endif
