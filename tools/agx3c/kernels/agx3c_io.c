// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S5: geometry of a test kernel, the input generator (the S0 generator, shared by nir/agx3c_dump.c and be/agx3c_main.c) and the reference runner. */
#include <string.h>
#include "agx3c_kernels.h"

static uint64_t rng_next(uint64_t *s)
{
   uint64_t z = (*s += 0x9e3779b97f4a7c15ull);
   z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
   z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
   return z ^ (z >> 31);
}

/* design 7.3 step 1: 50% uniform random, 25% special list, 25% powers of two +- 1 (the S0 generator, unchanged) */
static uint32_t gen_word(uint64_t *s)
{
   static const uint32_t special[] = {
      0, 1, 2, 3, 4, 5, 6, 7, 8, 0xffffffffu, 0x7fffffffu, 0x80000000u, 0x80000001u,
      0x7f800000u /* inf */, 0xff800000u, 0x7fc00000u /* nan */, 0x00000001u /* denorm */,
      0x007fffffu /* denorm */, 0x00800000u, 0x3f800000u, 0xbf800000u, 0x4b800000u /* 2^24 */,
      0x01000001u /* 2^24+1 */, 0x00ffffffu /* 2^24-1 */, 0x0000ffffu, 0xffff0000u, 31, 32, 33,
   };
   uint64_t r = rng_next(s);
   switch (r & 3) {
   case 0:
   case 1:
      return (uint32_t)(r >> 8);
   case 2:
      return special[(r >> 8) % (sizeof(special) / sizeof(special[0]))];
   default:
      return ((uint32_t)1 << ((r >> 8) & 31)) + (uint32_t)((int32_t)((r >> 16) % 3) - 1);
   }
}

void agx3c_k_grid(const struct agx3c_kernel *k, unsigned grid[3], unsigned local[3])
{
   for (unsigned i = 0; i < 3; i++) {
      grid[i] = k->grid[i] ? k->grid[i] : (i == 0 ? AGX3C_LANES : 1);
      local[i] = k->local[i] ? k->local[i] : (i == 0 ? AGX3C_LANES : 1);
   }
}

unsigned agx3c_k_in_words(const struct agx3c_kernel *k) { return k->in_words ? k->in_words : AGX3C_IN_WORDS; }
unsigned agx3c_k_xin_words(const struct agx3c_kernel *k) { return k->xin_words ? k->xin_words : AGX3C_IN2_WORDS; }

unsigned agx3c_k_threads(const struct agx3c_kernel *k)
{
   unsigned g[3], l[3];
   agx3c_k_grid(k, g, l);
   return g[0] * g[1] * g[2];
}

void agx3c_gen_inputs_k(const struct agx3c_kernel *k, unsigned seed, uint32_t *const x[AGX3C_MAX_SLOTS])
{
   uint64_t s = 0x5eed0000ull + seed * 0x1000193ull;
   unsigned nin = agx3c_k_in_words(k), nx = agx3c_k_xin_words(k);
   for (unsigned i = 0; i < nin; i++)
      x[0][i] = gen_word(&s);
   for (unsigned slot = 2; slot < AGX3C_MAX_SLOTS; slot++) {
      if (!x[slot])
         continue;
      for (unsigned i = 0; i < nx; i++)
         x[slot][i] = gen_word(&s);
   }
}

void agx3c_fill_out(const struct agx3c_kernel *k, uint32_t *out)
{
   for (unsigned i = 0; i < k->nout; i++)
      out[i] = i < k->ninit ? k->init[i] : AGX3C_SENTINEL;
}

void agx3c_gen_args(const struct agx3c_kernel *k, unsigned seed, uint32_t args[16])
{
   uint64_t s = 0xa7650000ull + seed * 0x1000193ull;
   for (unsigned i = 0; i < 16; i++)
      args[i] = i < k->nargs ? gen_word(&s) : 0;
}

void agx3c_run_ref_k(const struct agx3c_kernel *k, uint32_t *const x[AGX3C_MAX_SLOTS], uint32_t *out)
{
   uint32_t none[16] = {0};
   agx3c_run_ref_ka(k, x, none, out);
}

void agx3c_run_ref_ka(const struct agx3c_kernel *k, uint32_t *const x[AGX3C_MAX_SLOTS], const uint32_t *args, uint32_t *out)
{
   struct agx3c_io io;
   memset(&io, 0, sizeof io);
   memcpy(io.args, args, sizeof io.args);
   for (unsigned i = 0; i < AGX3C_MAX_SLOTS; i++)
      io.x[i] = x[i];
   io.in = x[0];
   io.in2 = x[2];
   io.out = out;
   agx3c_k_grid(k, io.grid, io.local);
   if (k->ref_all) {
      k->ref_all(&io);
      return;
   }
   /* workgroups in x-fastest order, threads inside a group in x-fastest order: only matters for references that are order-sensitive (none are) */
   for (unsigned gz = 0; gz < io.grid[2] / io.local[2]; gz++)
      for (unsigned gy = 0; gy < io.grid[1] / io.local[1]; gy++)
         for (unsigned gx = 0; gx < io.grid[0] / io.local[0]; gx++)
            for (unsigned lz = 0; lz < io.local[2]; lz++)
               for (unsigned ly = 0; ly < io.local[1]; ly++)
                  for (unsigned lx = 0; lx < io.local[0]; lx++) {
                     io.wg[0] = gx, io.wg[1] = gy, io.wg[2] = gz;
                     io.lid[0] = lx, io.lid[1] = ly, io.lid[2] = lz;
                     io.gid[0] = gx * io.local[0] + lx;
                     io.gid[1] = gy * io.local[1] + ly;
                     io.gid[2] = gz * io.local[2] + lz;
                     k->ref(&io, io.gid[0]);
                  }
}
