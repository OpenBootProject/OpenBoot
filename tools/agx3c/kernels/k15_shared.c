// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k15: threadgroup memory and barrier (S5 item 4): one workgroup of 64 threads, a 64-word shared array, two barriers.
 *   sh[l] = in[i] ^ (i * 3)                         l = local_invocation_id.x, i = global_invocation_id.x
 *   barrier
 *   b = sh[63 - l] + sh[(l + 1) & 63]              (other lanes' writes, both through computed index registers)
 *   barrier
 *   sh[l] = b                                       (second phase: overwrites every word)
 *   barrier
 *   out[i] = sh[(l + 5) & 63] ^ sh[63 - l]         (reads the second phase of other lanes)
 * The shapes are those of g3_tg_rev_i (store at the local id, barrier, load at 63 - id); the lane-by-lane NIR evaluator cannot run it. */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k15");
   nir_builder *b = &k.b;
   k.b.shader->info.shared_size = 256;
   nir_def *l = nir_channel(b, nir_load_local_invocation_id(b), 0);
   nir_def *loff = nir_ishl_imm(b, l, 2);
   nir_def *a = nir_ixor(b, kb_ld(&k, 0, k.byte_off), nir_imul_imm(b, k.gid, 3));
   nir_store_shared(b, a, loff, .align_mul = 4, .write_mask = 1);
   nir_barrier(b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP, .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
   nir_def *i1 = nir_isub(b, nir_imm_int(b, 63), l), *i2 = nir_iand_imm(b, nir_iadd_imm(b, l, 1), 63);
   nir_def *x = nir_load_shared(b, 1, 32, nir_ishl_imm(b, i1, 2), .align_mul = 4);
   nir_def *y = nir_load_shared(b, 1, 32, nir_ishl_imm(b, i2, 2), .align_mul = 4);
   nir_def *bb = nir_iadd(b, x, y);
   nir_barrier(b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP, .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
   nir_store_shared(b, bb, loff, .align_mul = 4, .write_mask = 1);
   nir_barrier(b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP, .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
   nir_def *i3 = nir_iand_imm(b, nir_iadd_imm(b, l, 5), 63);
   nir_def *z = nir_ixor(b, nir_load_shared(b, 1, 32, nir_ishl_imm(b, i3, 2), .align_mul = 4),
                         nir_load_shared(b, 1, 32, nir_ishl_imm(b, i1, 2), .align_mul = 4));
   kb_st(&k, 1, k.byte_off, z);
   return kb_finish(&k);
}
static void ref_all(const struct agx3c_io *io)
{
   uint32_t sh[64], t[64];
   for (unsigned l = 0; l < 64; l++)
      sh[l] = io->in[l] ^ (l * 3u);
   for (unsigned l = 0; l < 64; l++)
      t[l] = sh[63 - l] + sh[(l + 1) & 63];
   for (unsigned l = 0; l < 64; l++)
      sh[l] = t[l];
   for (unsigned l = 0; l < 64; l++)
      io->out[l] = sh[(l + 5) & 63] ^ sh[63 - l];
}
const struct agx3c_kernel agx3c_k15 = {"k15", "shared array: sh[l] = in^(3i); barrier; b = sh[63-l] + sh[(l+1)&63]; barrier; sh[l] = b; barrier; out = sh[(l+5)&63] ^ sh[63-l]",
                                       AGX3C_LANES, 2, 0, 0, build, NULL, .tgmem = 256, .ref_all = ref_all, .flags = AGX3C_K_NO_EVAL,
                                       .notes = "shared memory 256 bytes (specLM word of the state block), three workgroup barriers"};
