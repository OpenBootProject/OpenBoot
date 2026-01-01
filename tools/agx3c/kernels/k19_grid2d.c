// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k19: a two-dimensional dispatch (S5 item 2): a 16 x 16 grid in 4 x 4 workgroups (the shape of the hardware kernel g5_d2d_16).
 *   x = global_invocation_id.x, y = .y, lx / ly = local_invocation_id.x / .y, gx / gy = workgroup_id.x / .y
 *   j = y * 16 + x
 *   out[j] = ((x * 0x9e37 + y * 0x85eb) ^ in[j]) + lx + (ly << 8) + (gx << 16) + (gy << 24)
 * Grid shape not hardware-proven: the 4-block pool the reference asks for (1.5) was not available for multi-row grids. */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin_geom("k19", 4, 4, 1);
   nir_builder *b = &k.b;
   nir_def *id = nir_load_global_invocation_id(b, 32), *lid = nir_load_local_invocation_id(b), *wg = nir_load_workgroup_id(b);
   nir_def *x = nir_channel(b, id, 0), *y = nir_channel(b, id, 1);
   nir_def *j = nir_iadd(b, nir_imul_imm(b, y, 16), x);
   nir_def *a = kb_ld(&k, 0, nir_ishl_imm(b, j, 2));
   nir_def *h = nir_ixor(b, nir_iadd(b, nir_imul_imm(b, x, 0x9e37), nir_imul_imm(b, y, 0x85eb)), a);
   nir_def *r = nir_iadd(b, h, nir_channel(b, lid, 0));
   r = nir_iadd(b, r, nir_ishl_imm(b, nir_channel(b, lid, 1), 8));
   r = nir_iadd(b, r, nir_ishl_imm(b, nir_channel(b, wg, 0), 16));
   r = nir_iadd(b, r, nir_ishl_imm(b, nir_channel(b, wg, 1), 24));
   kb_st(&k, 1, nir_ishl_imm(b, j, 2), r);
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t unused)
{
   uint32_t x = io->gid[0], y = io->gid[1], j = y * 16 + x;
   io->out[j] = ((x * 0x9e37u + y * 0x85ebu) ^ io->in[j]) + io->lid[0] + (io->lid[1] << 8) + (io->wg[0] << 16) + (io->wg[1] << 24);
}
const struct agx3c_kernel agx3c_k19 = {"k19", "16x16 grid, 4x4 groups: out[y*16+x] = hash(x,y) ^ in + local ids + group ids", 256, 2, 0, 0, build, ref,
                                       .grid = {16, 16, 1}, .local = {4, 4, 1}, .in_words = 256, .flags = AGX3C_K_GRID_UNPROVEN,
                                       .notes = "2-D grid: grid shape not hardware-proven"};
