// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S4: shared liveness helpers (bit sets over virtual registers, operand read/write lists, block liveness).
 * Moved out of agx3_lastuse.c so the register allocator and the validators use the same code. */
#ifndef AGX3_LIVE_H
#define AGX3_LIVE_H
#include <stdlib.h>
#include <string.h>
#include "agx3_ir.h"

struct bs {
   uint64_t *w;
   unsigned nw;
};

static inline struct bs bs_new(unsigned nbits)
{
   struct bs b = {calloc((nbits + 63) / 64 + 1, 8), (nbits + 63) / 64 + 1};
   return b;
}
static inline void bs_free(struct bs *b) { free(b->w); }
static inline bool bs_get(const struct bs *b, unsigned i) { return b->w[i / 64] >> (i % 64) & 1; }
static inline void bs_set(struct bs *b, unsigned i) { b->w[i / 64] |= 1ull << (i % 64); }
static inline void bs_clr(struct bs *b, unsigned i) { b->w[i / 64] &= ~(1ull << (i % 64)); }
static inline bool bs_or(struct bs *dst, const struct bs *src) /* returns true if dst changed */
{
   bool ch = false;
   for (unsigned k = 0; k < dst->nw; k++) {
      uint64_t n = dst->w[k] | src->w[k];
      ch |= n != dst->w[k];
      dst->w[k] = n;
   }
   return ch;
}
static inline void bs_copy(struct bs *dst, const struct bs *src) { memcpy(dst->w, src->w, dst->nw * 8); }

struct rw {
   unsigned n;
   struct {
      unsigned opi, v;
      bool is_dst, is_data;
   } e[AGX3_MAX_OPS];
};

static inline void rw_cb(struct agx3_instr *i, unsigned opi, bool is_dst, bool is_data, void *p)
{
   struct rw *r = p;
   r->e[r->n].opi = opi;
   r->e[r->n].v = i->ops[opi].v;
   r->e[r->n].is_dst = is_dst;
   r->e[r->n].is_data = is_data;
   r->n++;
}

static inline void rw_of(const struct agx3_instr *i, struct rw *r)
{
   r->n = 0;
   agx3_foreach_reg((struct agx3_instr *)i, rw_cb, r);
}



struct agx3_live { struct bs *in, *out; };
struct agx3_live agx3_compute_liveness(const struct agx3_func *f);
void agx3_free_liveness(struct agx3_live *L, unsigned nb);
#endif
