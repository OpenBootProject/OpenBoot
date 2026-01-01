// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx3_live.h"

struct agx3_live agx3_compute_liveness(const struct agx3_func *f)
{
   unsigned nb = f->nblocks, nv = f->nvregs + 1;
   struct agx3_live L = {calloc(nb, sizeof(struct bs)), calloc(nb, sizeof(struct bs))};
   struct bs *use = calloc(nb, sizeof(struct bs)), *def = calloc(nb, sizeof(struct bs));
   for (unsigned b = 0; b < nb; b++) {
      L.in[b] = bs_new(nv);
      L.out[b] = bs_new(nv);
      use[b] = bs_new(nv);
      def[b] = bs_new(nv);
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         struct rw r;
         rw_of(&f->blocks[b].ins[k], &r);
         for (unsigned e = 0; e < r.n; e++)
            if (!r.e[e].is_dst && !bs_get(&def[b], r.e[e].v))
               bs_set(&use[b], r.e[e].v);
         for (unsigned e = 0; e < r.n; e++)
            if (r.e[e].is_dst)
               bs_set(&def[b], r.e[e].v);
      }
   }
   bool ch = true;
   while (ch) {
      ch = false;
      for (int b = nb - 1; b >= 0; b--) {
         for (unsigned s = 0; s < f->blocks[b].nsucc; s++)
            ch |= bs_or(&L.out[b], &L.in[f->blocks[b].succ[s]]);
         struct bs t = bs_new(nv);
         bs_copy(&t, &L.out[b]);
         for (unsigned v = 0; v < nv; v++)
            if (bs_get(&def[b], v))
               bs_clr(&t, v);
         bs_or(&t, &use[b]);
         ch |= bs_or(&L.in[b], &t);
         bs_free(&t);
      }
   }
   for (unsigned b = 0; b < nb; b++) {
      bs_free(&use[b]);
      bs_free(&def[b]);
   }
   free(use);
   free(def);
   return L;
}

void agx3_free_liveness(struct agx3_live *L, unsigned nb)
{
   for (unsigned b = 0; b < nb; b++) {
      bs_free(&L->in[b]);
      bs_free(&L->out[b]);
   }
   free(L->in);
   free(L->out);
}

