// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k20: three-dimensional ids, local ids, workgroup ids, workgroup size and linear local index (S5 item 2): 4 x 4 x 4 grid in 2 x 2 x 2 groups
 * (the shape of the hardware kernels g5_d3d_tid / g5_d3d_loc).
 *   j = (z * 4 + y) * 4 + x
 *   out[j]      = lx | ly << 4 | lz << 8 | gx << 12 | gy << 16 | gz << 20 | idx << 24     idx = local_invocation_index
 *   out[64 + j] = sx | sy << 4 | sz << 8 | (x + y + z) << 12                              s = workgroup size
 * Grid shape not hardware-proven. */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin_geom("k20", 2, 2, 2);
   nir_builder *b = &k.b;
   nir_def *id = nir_load_global_invocation_id(b, 32), *lid = nir_load_local_invocation_id(b), *wg = nir_load_workgroup_id(b);
   nir_def *sz = nir_load_workgroup_size(b), *li = nir_load_local_invocation_index(b);
   nir_def *x = nir_channel(b, id, 0), *y = nir_channel(b, id, 1), *z = nir_channel(b, id, 2);
   nir_def *j = nir_iadd(b, nir_imul_imm(b, nir_iadd(b, nir_imul_imm(b, z, 4), y), 4), x);
   nir_def *r = nir_channel(b, lid, 0);
   r = nir_ior(b, r, nir_ishl_imm(b, nir_channel(b, lid, 1), 4));
   r = nir_ior(b, r, nir_ishl_imm(b, nir_channel(b, lid, 2), 8));
   r = nir_ior(b, r, nir_ishl_imm(b, nir_channel(b, wg, 0), 12));
   r = nir_ior(b, r, nir_ishl_imm(b, nir_channel(b, wg, 1), 16));
   r = nir_ior(b, r, nir_ishl_imm(b, nir_channel(b, wg, 2), 20));
   r = nir_ior(b, r, nir_ishl_imm(b, li, 24));
   kb_st(&k, 1, nir_ishl_imm(b, j, 2), r);
   nir_def *s = nir_channel(b, sz, 0);
   s = nir_ior(b, s, nir_ishl_imm(b, nir_channel(b, sz, 1), 4));
   s = nir_ior(b, s, nir_ishl_imm(b, nir_channel(b, sz, 2), 8));
   s = nir_ior(b, s, nir_ishl_imm(b, nir_iadd(b, nir_iadd(b, x, y), z), 12));
   kb_st(&k, 1, nir_iadd_imm(b, nir_ishl_imm(b, j, 2), 256), s);
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t unused)
{
   uint32_t x = io->gid[0], y = io->gid[1], z = io->gid[2], j = (z * 4 + y) * 4 + x;
   uint32_t idx = (io->lid[2] * io->local[1] + io->lid[1]) * io->local[0] + io->lid[0];
   io->out[j] = io->lid[0] | io->lid[1] << 4 | io->lid[2] << 8 | io->wg[0] << 12 | io->wg[1] << 16 | io->wg[2] << 20 | idx << 24;
   io->out[64 + j] = io->local[0] | io->local[1] << 4 | io->local[2] << 8 | (x + y + z) << 12;
}
const struct agx3c_kernel agx3c_k20 = {"k20", "4x4x4 grid, 2x2x2 groups: local / group / global ids, group size, linear local index", 128, 2, 0, 0, build, ref,
                                       .grid = {4, 4, 4}, .local = {2, 2, 2}, .flags = AGX3C_K_GRID_UNPROVEN,
                                       .notes = "3-D grid: grid shape not hardware-proven"};
