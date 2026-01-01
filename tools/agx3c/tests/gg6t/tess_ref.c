// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG6T host reference: tools/agx3c/tess/agx_tess.h (Microsoft's D3D11 reference tessellator as adapted by
 * Mesa and agx3c, MIT) compiled as C.  Usage: tess_ref DOMAIN(0 tri, 1 quad, 2 isoline) HEAP_IN HEAP_OUT
 * The heap holds struct agx_tess_params at byte 0; the program runs COUNT on every patch, the inclusive
 * prefix sums of the 4 count words (what the prefix_sum kernel does), then EMIT on every patch. */
#include <stdio.h>
#include <stdlib.h>
#include "agx_tess.h"

int main(int argc, char **argv)
{
   if (argc != 4) return 2;
   int domain = atoi(argv[1]);
   FILE *f = fopen(argv[2], "rb");
   if (!f) return 1;
   fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
   unsigned char *heap = malloc(n);
   if (fread(heap, 1, n, f) != (size_t)n) return 1;
   fclose(f);
   struct agx_tess_params *p = (struct agx_tess_params *)heap;
   for (int mode = 0; mode < 2; mode++) {
      for (uint patch = p->base; patch < p->count; patch++) {
         if (mode == 0) { uint *c = agx_counts(p, patch); c[0] = c[1] = c[2] = c[3] = 0; }
         if (domain == 0) poly_tess_tri_process(p, patch, mode);
         else if (domain == 1) poly_tess_quad_process(p, patch, mode, 3);
         else poly_tess_isoline_process(p, patch, mode);
      }
      if (mode == 0)
         for (uint patch = 1; patch < p->count; patch++)
            for (int w = 0; w < 4; w++) agx_counts(p, patch)[w] += agx_counts(p, patch - 1)[w];
   }
   f = fopen(argv[3], "wb");
   fwrite(heap, 1, n, f);
   fclose(f);
   return 0;
}
