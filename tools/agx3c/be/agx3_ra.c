// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2021 Alyssa Rosenzweig
// SPDX-FileCopyrightText: 2022 Collabora Ltd.
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S4: register allocation (design D5) and its validator.
 *
 * Structure modelled on Mesa's agx_register_allocate.c / agx_liveness.c (src/asahi/compiler, MIT licence): liveness over the
 * CFG, an interference relation between values, greedy assignment of registers with reuse after the last use. What is NOT carried
 * over from Mesa: its encodings and its "kill" semantics (AGX2); the last-use bit is a separate pass (agx3_lastuse.c).
 *
 * Copyright 2026 Sasha Kot. Parts follow Mesa's agx_register_allocate.c, Copyright 2021 Alyssa Rosenzweig,
 * Copyright 2022 Collabora Ltd. Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
 * associated documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to
 * whom the Software is furnished to do so, subject to the following conditions: The above copyright notice and this permission
 * notice shall be included in all copies or substantial portions of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT
 * WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
 * PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR
 * THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * Algorithm (docs/BACKEND.md "Register allocation"):
 *   1. liveness of the virtual registers over the block graph of agx3_cf.c (back edges included);
 *   2. interference: a definition interferes with everything live after the instruction (a copy `d = s` is exempt for s);
 *      a device load's destination also interferes with its own sources (no hardware-passed kernel reads the index of a load
 *      that overwrites it with the drop bit; the only overlaps in the corpus carry #0x00);
 *   3. aggressive coalescing of the phi copies (`op11079 d, #0, #0, s`): union-find over the values, two webs merge when no
 *      interference edge joins them (edges of a merged web are the union). Values defined by a token producer (device load,
 *      rld) are never merged: the wait of the copy that reads them must stay where the token pass expects it;
 *   4. the copies whose two sides are one web disappear; liveness and interference are rebuilt (no exemption);
 *   5. greedy assignment in order of first appearance: lowest free register that fits the class (compact), or the free register
 *      with the best score against the encoder's source-register domains (corpus). A web is one value: every definition of it
 *      writes the same register, so loop-carried values keep their register across the back edge.
 * If assignment with coalescing runs out of registers it is retried without; if that also fails: "out of registers".
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "agx3_live.h"
#include "agx3_ra_domains.h"

#define NHALVES (2 * AGX3_NUM_GPRS)

unsigned agx3_rclass_size(unsigned cls)
{
   static const unsigned sz[RC_COUNT] = {2, 1, 4, 8};
   return cls < RC_COUNT ? sz[cls] : 2;
}

unsigned agx3_rclass_align(unsigned cls)
{
   static const unsigned al[RC_COUNT] = {2, 1, 4, 4};
   return cls < RC_COUNT ? al[cls] : 2;
}

unsigned agx3_vreg_class(const struct agx3_func *f, unsigned v)
{
   return f->vclass && v < f->vclass_n ? f->vclass[v] : RC_R32;
}

/* a plain move: op11079 with immediate 0, no modifier / shift on the source (operand 4) and whole registers on both sides. CAPTURE-G-COMPILER 17.1: operand 4 was not checked, so
 * `op11079 d, #0, #0, x, #0x200` (0 + x << 2, what the integer-immediate peephole makes of `iadd 0, x << 2`) counted as a copy: coalesced, then removed as `d = d` (the shift lost),
 * and build_ifg left out the edge between d and x. */
static bool is_copy(const struct agx3_instr *i)
{
   return i->id == 11079 && i->nops == 5 && i->ops[0].kind == OPK_DST && i->ops[3].kind == OPK_SRC && !i->ops[0].half &&
          !i->ops[3].half && i->ops[1].imm == 0 && i->ops[2].imm == 0 && i->ops[4].imm == 0 && !i->ops[0].off && !i->ops[0].ntup && !i->ops[3].off && !i->ops[3].ntup;
}

static bool is_token_producer(const struct agx3_instr *i) { return agx3_is_producer_load(i->id) || agx3_is_producer_rld(i->id); }

static unsigned usable_regs(void) { return agx3_opts.ra_limit && agx3_opts.ra_limit < AGX3_NUM_GPRS ? agx3_opts.ra_limit : AGX3_NUM_GPRS; }

/* ---- bit matrix ---- */
static void edge(struct bs *g, unsigned a, unsigned b)
{
   if (a == b)
      return;
   bs_set(&g[a], b);
   bs_set(&g[b], a);
}

struct pressure {
   unsigned max;         /* halves live at once */
   unsigned blk, idx;
};

static unsigned wsize(const unsigned *size, const struct bs *s, unsigned nv)
{
   unsigned t = 0;
   for (unsigned w = 0; w < s->nw; w++)
      for (uint64_t m = s->w[w]; m; m &= m - 1) {
         unsigned v = w * 64 + __builtin_ctzll(m);
         if (v < nv)
            t += size[v];
      }
   return t;
}

/* interference from liveness. exempt: a copy's destination does not interfere with its source */
static void build_ifg(const struct agx3_func *f, const struct agx3_live *L, struct bs *g, bool exempt, const unsigned *size,
                      struct pressure *pr)
{
   unsigned nv = f->nvregs;
   pr->max = 0;
   pr->blk = pr->idx = 0;
   for (unsigned b = 0; b < f->nblocks; b++) {
      const struct agx3_block *blk = &f->blocks[b];
      struct bs live = bs_new(nv + 1);
      bs_copy(&live, &L->out[b]);
      unsigned cur = wsize(size, &live, nv);
      if (cur > pr->max) {
         pr->max = cur;
         pr->blk = b;
         pr->idx = blk->n;
      }
      for (int k = (int)blk->n - 1; k >= 0; k--) {
         const struct agx3_instr *i = &blk->ins[k];
         struct rw r;
         rw_of(i, &r);
         unsigned copy_src = exempt && is_copy(i) ? i->ops[3].v : ~0u;
         bool load = agx3_is_producer_load(i->id) || i->id == AGX3_ID_QBUILD;   /* QBUILD: its moves run in order, so the tuple must not overlap a source */
         unsigned extra = 0;
         for (unsigned e = 0; e < r.n; e++) {
            if (!r.e[e].is_dst)
               continue;
            unsigned d = r.e[e].v;
            for (unsigned w = 0; w < live.nw; w++)
               for (uint64_t m = live.w[w]; m; m &= m - 1) {
                  unsigned u = w * 64 + __builtin_ctzll(m);
                  if (u != d && u != copy_src && u < nv)
                     edge(g, d, u);
               }
            for (unsigned e2 = 0; e2 < r.n; e2++)
               if (r.e[e2].is_dst && r.e[e2].v != d)
                  edge(g, d, r.e[e2].v);
               else if (load && !r.e[e2].is_dst)
                  edge(g, d, r.e[e2].v);
            if (!bs_get(&live, d))
               extra += size[d];
         }
         if (cur + extra > pr->max) {
            pr->max = cur + extra;
            pr->blk = b;
            pr->idx = k;
         }
         for (unsigned e = 0; e < r.n; e++)
            if (r.e[e].is_dst && bs_get(&live, r.e[e].v)) {
               bs_clr(&live, r.e[e].v);
               cur -= size[r.e[e].v];
            }
         for (unsigned e = 0; e < r.n; e++)
            if (!r.e[e].is_dst && !bs_get(&live, r.e[e].v)) {
               bs_set(&live, r.e[e].v);
               cur += size[r.e[e].v];
            }
         if (cur > pr->max) {
            pr->max = cur;
            pr->blk = b;
            pr->idx = k;
         }
      }
      bs_free(&live);
   }
}

static unsigned find(unsigned *p, unsigned v)
{
   while (p[v] != v) {
      p[v] = p[p[v]];
      v = p[v];
   }
   return v;
}

struct rename_ctx {
   const unsigned *root;
};

static void rename_cb(struct agx3_instr *i, unsigned opi, bool is_dst, bool is_data, void *p)
{
   (void)is_dst;
   (void)is_data;
   const struct rename_ctx *c = p;
   i->ops[opi].v = c->root[i->ops[opi].v];
}

/* ---- the corpus policy: source-register domains of the encoder table (generated, see be/gen_ra_domains.py) ---- */
static const struct agx3_ra_domain *domain_of(unsigned id, unsigned opi)
{
   for (unsigned k = 0; k < agx3_ra_ndomains; k++)
      if (agx3_ra_domains[k].id == id && agx3_ra_domains[k].opi == opi)
         return &agx3_ra_domains[k];
   return NULL;
}

struct use {
   const struct agx3_ra_domain *dom;
};

struct uses {
   struct use *u;
   unsigned n, cap;
};

static void add_use(struct uses *U, unsigned v, const struct agx3_ra_domain *d)
{
   struct uses *x = &U[v];
   if (x->n == x->cap) {
      x->cap = x->cap ? 2 * x->cap : 4;
      x->u = realloc(x->u, x->cap * sizeof(*x->u));
   }
   x->u[x->n++].dom = d;
}

static int dom_has(const struct agx3_ra_domain *d, unsigned r) { return r < 192 && (d->m[r / 64] >> (r % 64) & 1); }

/* ---- assignment ---- */
static bool range_free(const uint64_t *occ, unsigned s, unsigned sz)
{
   for (unsigned h = s; h < s + sz; h++)
      if (occ[h / 64] >> (h % 64) & 1)
         return false;
   return true;
}

struct colouring {
   unsigned *slot;   /* vreg -> start half, ~0 = not placed */
};

static AGX3_TLS bool pin_conflict_flag;

static bool colour(struct agx3_func *f, const struct bs *g, const unsigned *size, const unsigned *align, const unsigned *order,
                   unsigned norder, const struct uses *U, unsigned *slot, unsigned *failed, const unsigned *pin)
{
   unsigned nv = f->nvregs, lim = usable_regs() * 2, bad_seen = 0;
   for (unsigned v = 0; v < nv; v++)
      slot[v] = ~0u;
   /* s2a: pinned values (live-ins / live-outs of a vertex body) sit in their registers before anything else is placed; two pinned values that are live together must not overlap */
   for (unsigned q = 0; q < norder; q++)
      if (pin[order[q]] != ~0u)
         slot[order[q]] = pin[order[q]] * 2;
   for (unsigned q = 0; q < norder; q++) {
      unsigned v = order[q];
      if (pin[v] == ~0u)
         continue;
      for (unsigned w = 0; w < g[v].nw; w++)
         for (uint64_t m = g[v].w[w]; m; m &= m - 1) {
            unsigned u = w * 64 + __builtin_ctzll(m);
            if (u < nv && u != v && pin[u] != ~0u && slot[u] < slot[v] + size[v] && slot[v] < slot[u] + size[u]) {
               *failed = v;
               pin_conflict_flag = true;
               return false;
            }
         }
   }
   /* P9HANG.md round 10 (AGX3C_SMPLO): the results of samples first (pass 0, below R<smp_lo>), then everything else (pass 1) */
   bool *smp = agx3_opts.smp_lo ? calloc(nv + 1, 1) : NULL;
   for (unsigned b = 0; smp && b < f->nblocks; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         const struct agx3_instr *i = &f->blocks[b].ins[k];
         unsigned id = i->id;
         if ((id == 15677 || id == 15693 || id == 15581 || id == 15597 || id == 16461 || id == 16349 || id == 16413 || id == 16445) && i->nops && i->ops[0].kind == OPK_DST && i->ops[0].v < nv)
            smp[i->ops[0].v] = true;
      }
   for (unsigned qq = 0; qq < (smp ? 2 * norder : norder); qq++) {
      const unsigned q = qq % norder, v = order[q];
      if (smp && smp[v] != (qq < norder))
         continue;
      const unsigned vlim = smp && smp[v] && 2 * agx3_opts.smp_lo < lim ? 2 * agx3_opts.smp_lo : lim;
      if (pin[v] != ~0u)
         continue;
      uint64_t occ[(NHALVES + 63) / 64 + 1] = {0};
      for (unsigned w = 0; w < g[v].nw; w++)
         for (uint64_t m = g[v].w[w]; m; m &= m - 1) {
            unsigned u = w * 64 + __builtin_ctzll(m);
            if (u < nv && slot[u] != ~0u)
               for (unsigned h = slot[u]; h < slot[u] + size[u]; h++)
                  occ[h / 64] |= 1ull << (h % 64);
         }
      int best = -1, best_score = -1000000;
      for (unsigned s = 0; s + size[v] <= vlim; s += align[v]) {
         if (!range_free(occ, s, size[v]))
            continue;
         int score = 0;
         if (agx3_opts.ra_policy == AGX3_RA_CORPUS && U && size[v] == 2)
            for (unsigned k = 0; k < U[v].n; k++)
               if (U[v].u[k].dom)
                  score += dom_has(U[v].u[k].dom, s / 2) ? 1 : -1;
         if (score > best_score) {
            best_score = score;
            best = (int)s;
            if (agx3_opts.ra_policy != AGX3_RA_CORPUS)
               break;     /* compact: the lowest free start */
         }
      }
      if (best < 0) {
         *failed = v;
         free(smp);
         return false;
      }
      slot[v] = (unsigned)best;
      if (agx3_opts.test_bad_ra == 1 && size[v] == 2)       /* test hook: a deliberate misallocation (the negative tests of S4) */
         for (unsigned w = 0; w < g[v].nw; w++)
            for (uint64_t m = g[v].w[w]; m; m &= m - 1) {
               unsigned u = w * 64 + __builtin_ctzll(m);
               if (u < nv && slot[u] != ~0u && size[u] == 2 && slot[u] != slot[v] && ++bad_seen == 4) {
                  slot[v] = slot[u];
                  m = 0;
                  w = g[v].nw;
                  break;
               }
            }
   }
   free(smp);
   return true;
}

struct fcb {
   struct agx3_func *f;
   const unsigned *slot;
};

static void fill_cb(struct agx3_instr *i, unsigned opi, bool is_dst, bool is_data, void *p)
{
   (void)is_dst;
   (void)is_data;
   struct fcb *c = p;
   i->ops[opi].reg = c->slot[i->ops[opi].v] / 2 + i->ops[opi].off;
}

static void save_blocks(const struct agx3_func *f, struct agx3_instr **s, unsigned *n)
{
   for (unsigned b = 0; b < f->nblocks; b++) {
      n[b] = f->blocks[b].n;
      s[b] = malloc((n[b] + 1) * sizeof(struct agx3_instr));
      memcpy(s[b], f->blocks[b].ins, n[b] * sizeof(struct agx3_instr));
   }
}

static void restore_blocks(struct agx3_func *f, struct agx3_instr **s, const unsigned *n)
{
   for (unsigned b = 0; b < f->nblocks; b++) {
      if (f->blocks[b].cap < n[b]) {
         f->blocks[b].ins = realloc(f->blocks[b].ins, (n[b] + 1) * sizeof(struct agx3_instr));
         f->blocks[b].cap = n[b];
      }
      memcpy(f->blocks[b].ins, s[b], n[b] * sizeof(struct agx3_instr));
      f->blocks[b].n = n[b];
   }
}

static void free_ifg(struct bs *g, unsigned nv)
{
   for (unsigned v = 0; v < nv; v++)
      bs_free(&g[v]);
   free(g);
}

static struct bs *new_ifg(unsigned nv)
{
   struct bs *g = calloc(nv + 1, sizeof(struct bs));
   for (unsigned v = 0; v < nv; v++)
      g[v] = bs_new(nv + 1);
   return g;
}

/* one attempt: coalesce (optionally), rewrite, rebuild, assign. false = out of registers (what/where in info) */
static bool attempt(struct agx3_func *f, bool coalesce, unsigned *slot, struct pressure *pr, unsigned *failed_v)
{
   unsigned nv = f->nvregs;
   unsigned *size = calloc(nv + 1, sizeof(unsigned)), *align = calloc(nv + 1, sizeof(unsigned));
   for (unsigned v = 0; v < nv; v++) {
      unsigned c = agx3_vreg_class(f, v);
      size[v] = agx3_rclass_size(c);
      align[v] = agx3_rclass_align(c);
   }
   f->ra_copies_removed = 0;
   pin_conflict_flag = false;
   unsigned *pin = malloc((nv + 1) * sizeof(unsigned));
   for (unsigned v = 0; v <= nv; v++)
      pin[v] = ~0u;
   for (unsigned q = 0; q < f->npins; q++)
      pin[f->pins[q].v] = f->pins[q].reg;
   if (coalesce) {
      struct agx3_live L = agx3_compute_liveness(f);
      struct bs *g = new_ifg(nv);
      struct pressure p0;
      build_ifg(f, &L, g, true, size, &p0);
      agx3_free_liveness(&L, f->nblocks);
      unsigned *parent = malloc((nv + 1) * sizeof(unsigned));
      bool *nocoal = calloc(nv + 1, 1);
      for (unsigned v = 0; v <= nv; v++)
         parent[v] = v;
      for (unsigned b = 0; b < f->nblocks; b++)
         for (unsigned k = 0; k < f->blocks[b].n; k++) {
            const struct agx3_instr *i = &f->blocks[b].ins[k];
            if (is_token_producer(i))
               for (unsigned o = 0; o < i->nops; o++)
                  if (i->ops[o].kind == OPK_DST)
                     nocoal[i->ops[o].v] = true;
         }
      for (unsigned v = 0; v < nv && f->vflag; v++)      /* S6: a spilled web keeps its own vreg (its stack stores name it), a reload target is a token producer anyway */
         if (v < f->vflag_n && f->vflag[v])
            nocoal[v] = true;
      for (unsigned b = 0; b < f->nblocks; b++)
         for (unsigned k = 0; k < f->blocks[b].n; k++) {
            const struct agx3_instr *i = &f->blocks[b].ins[k];
            if (!is_copy(i))
               continue;
            unsigned d = find(parent, i->ops[0].v), s = find(parent, i->ops[3].v);
            if (d == s || nocoal[d] || nocoal[s] || size[d] != size[s] || align[d] != align[s] || bs_get(&g[d], s))
               continue;
            if (pin[d] != ~0u && pin[s] != ~0u && pin[d] != pin[s])      /* s2a: two values pinned to different registers are never one web */
               continue;
            unsigned pm = pin[d] != ~0u ? pin[d] : pin[s];
            if (pm != ~0u) {                 /* the merged web would be pinned to pm: no value pinned to pm may be live while one of its members is (that would be a conflict the colouring cannot resolve) */
               bool bad = false;
               for (unsigned w = 0; w < g[d].nw && !bad; w++)
                  for (uint64_t m = g[d].w[w] | g[s].w[w]; m && !bad; m &= m - 1) {
                     unsigned u = w * 64 + __builtin_ctzll(m);
                     if (u < nv) {
                        unsigned r = find(parent, u);
                        if (r != d && r != s && pin[r] == pm)
                           bad = true;
                     }
                  }
               if (bad)
                  continue;
            }
            pin[d] = pm;
            /* merge s into d: the interference of the web is the union */
            parent[s] = d;
            nocoal[d] |= nocoal[s];
            for (unsigned w = 0; w < g[s].nw; w++)
               for (uint64_t m = g[s].w[w]; m; m &= m - 1) {
                  unsigned u = w * 64 + __builtin_ctzll(m);
                  if (u < nv) {
                     bs_set(&g[d], u);
                     bs_set(&g[u], d);
                  }
               }
         }
      unsigned *root = malloc((nv + 1) * sizeof(unsigned));
      for (unsigned v = 0; v <= nv; v++)
         root[v] = find(parent, v);
      struct rename_ctx rc = {root};
      for (unsigned b = 0; b < f->nblocks; b++) {
         struct agx3_block *blk = &f->blocks[b];
         unsigned w = 0;
         for (unsigned k = 0; k < blk->n; k++) {
            struct agx3_instr *i = &blk->ins[k];
            agx3_foreach_reg(i, rename_cb, &rc);
            if (is_copy(i) && i->ops[0].v == i->ops[3].v) {
               f->ra_copies_removed++;
               continue;
            }
            if (w != k)
               blk->ins[w] = *i;
            w++;
         }
         blk->n = w;
      }
      free(root);
      free(parent);
      free(nocoal);
      free_ifg(g, nv);
   }
   struct agx3_live L = agx3_compute_liveness(f);
   struct bs *g = new_ifg(nv);
   build_ifg(f, &L, g, false, size, pr);
   agx3_free_liveness(&L, f->nblocks);
   /* order of first appearance; uses per value for the corpus policy */
   unsigned *order = malloc((nv + 1) * sizeof(unsigned)), norder = 0;
   bool *seen = calloc(nv + 1, 1);
   struct uses *U = agx3_opts.ra_policy == AGX3_RA_CORPUS ? calloc(nv + 1, sizeof(struct uses)) : NULL;
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         struct agx3_instr *i = &f->blocks[b].ins[k];
         struct rw r;
         rw_of(i, &r);
         for (unsigned e = 0; e < r.n; e++) {
            unsigned v = r.e[e].v;
            if (!seen[v]) {
               seen[v] = true;
               order[norder++] = v;
            }
            if (U && !r.e[e].is_dst && !i->ops[r.e[e].opi].half)
               add_use(U, v, domain_of(i->id, r.e[e].opi));
         }
      }
   bool ok = colour(f, g, size, align, order, norder, U, slot, failed_v, pin);
   if (U) {
      for (unsigned v = 0; v <= nv; v++)
         free(U[v].u);
      free(U);
   }
   free(seen);
   free(order);
   free_ifg(g, nv);
   free(size);
   free(align);
   free(pin);
   return ok;
}

bool agx3_ra_failed_pressure(const char *err) { return !strncmp(err, "out of registers", 16); }

bool agx3_ra_once(struct agx3_func *f, char *err, size_t errsz)
{
   if (agx3_opts.ra_policy == AGX3_RA_TRIVIAL)
      return agx3_ra_trivial(f, err, errsz);
   unsigned nv = f->nvregs;
   unsigned *slot = malloc((nv + 1) * sizeof(unsigned));
   unsigned *nbl = malloc((f->nblocks + 1) * sizeof(unsigned));
   struct agx3_instr **saved = malloc((f->nblocks + 1) * sizeof(*saved));
   save_blocks(f, saved, nbl);
   struct pressure pr = {0, 0, 0};
   unsigned failed = 0;
   bool ok = false;
   unsigned saved_policy = agx3_opts.ra_policy;
   for (unsigned pass = 0; pass < 3 && !ok; pass++) {
      /* pass 0: coalescing, requested policy; pass 1: no coalescing; pass 2: compact (the corpus policy may need more registers) */
      if (pass > 0)
         restore_blocks(f, saved, nbl);
      if (pass == 1 && agx3_opts.ra_no_coalesce)
         continue;
      if (pass == 2 && saved_policy == AGX3_RA_COMPACT)
         break;
      if (pass == 2)
         agx3_opts.ra_policy = AGX3_RA_COMPACT;
      ok = attempt(f, pass == 0 && !agx3_opts.ra_no_coalesce, slot, &pr, &failed);
      if (pass == 2)
         agx3_opts.ra_policy = saved_policy;
      if (!ok && pr.max > 2 * usable_regs() && (pass != 0 || agx3_opts.ra_no_coalesce))
         break;     /* no policy can help */
   }
   if (!ok && pin_conflict_flag) {
      snprintf(err, errsz, "pinned registers conflict: v%u is pinned to a register that a value live at the same time holds (the vertex body cannot keep the captured fetch / output register interface)", failed);
      restore_blocks(f, saved, nbl);
   } else if (!ok) {
      unsigned need = (pr.max + 1) / 2;
      if (need > usable_regs())
         snprintf(err, errsz,
                  "out of registers (spilling is stage S6): %u 32-bit registers are live at once (block %u, instruction %u), "
                  "only %u are usable (R0..R%u)", need, pr.blk, pr.idx, usable_regs(), usable_regs() - 1);
      else
         snprintf(err, errsz,
                  "out of registers (spilling is stage S6): the greedy assignment found no place for v%u (at most %u live at once, "
                  "%u usable)", failed, need, usable_regs());
      restore_blocks(f, saved, nbl);
   } else {
      free(f->reg);
      f->reg = malloc((nv + 1) * sizeof(unsigned));
      for (unsigned v = 0; v <= nv; v++)
         f->reg[v] = slot[v] == ~0u ? ~0u : slot[v] / 2;
      free(f->vhalf);
      f->vhalf = NULL;
      bool anyh = false;
      for (unsigned v = 0; v < nv; v++)
         anyh |= agx3_vreg_class(f, v) == RC_H16;
      if (anyh) {
         f->vhalf = calloc(nv + 1, sizeof(unsigned));
         for (unsigned v = 0; v < nv; v++)
            if (slot[v] != ~0u)
               f->vhalf[v] = slot[v] % 2;
      }
      struct fcb c = {f, slot};
      unsigned top = 0;
      for (unsigned b = 0; b < f->nblocks; b++)
         for (unsigned k = 0; k < f->blocks[b].n; k++)
            agx3_foreach_reg(&f->blocks[b].ins[k], fill_cb, &c);
      for (unsigned v = 0; v < nv; v++)
         if (slot[v] != ~0u) {
            unsigned c2 = agx3_vreg_class(f, v), end = (slot[v] + agx3_rclass_size(c2) + 1) / 2;
            if (end > top)
               top = end;
         }
      f->num_gprs = top;
      f->ra_pressure = (pr.max + 1) / 2;
   }
   for (unsigned b = 0; b < f->nblocks; b++)
      free(saved[b]);
   free(saved);
   free(nbl);
   free(slot);
   return ok;
}

/* ---- validator ---- */
static bool overlap(const struct agx3_func *f, const unsigned *reg, const unsigned *half, unsigned a, unsigned b)
{
   unsigned ca = agx3_vreg_class(f, a), cb = agx3_vreg_class(f, b);
   unsigned sa = reg[a] * 2 + (half ? half[a] : 0), sb = reg[b] * 2 + (half ? half[b] : 0);
   return sa < sb + agx3_rclass_size(cb) && sb < sa + agx3_rclass_size(ca);
}

bool agx3_validate_ra(const struct agx3_func *f, char *err, size_t errsz)
{
   unsigned nv = f->nvregs;
   unsigned *reg = malloc((nv + 1) * sizeof(unsigned));
   for (unsigned v = 0; v <= nv; v++)
      reg[v] = ~0u;
   bool ok = true;
   /* one register per value, R126 / R127 and beyond never used, class alignment */
   for (unsigned b = 0; b < f->nblocks && ok; b++)
      for (unsigned k = 0; k < f->blocks[b].n && ok; k++) {
         struct agx3_instr *i = (struct agx3_instr *)&f->blocks[b].ins[k];
         struct rw r;
         rw_of(i, &r);
         for (unsigned e = 0; e < r.n && ok; e++) {
            const struct agx3_op *o = &i->ops[r.e[e].opi];
            unsigned v = o->v;
            if (v >= nv) {
               snprintf(err, errsz, "block %u instr %u: virtual register v%u out of range", b, k, v);
               ok = false;
            } else if (o->reg - o->off >= AGX3_NUM_GPRS || o->reg >= AGX3_NUM_GPRS) {
               snprintf(err, errsz, "block %u instr %u (op%u): R%u is not a usable register (R0..R%d; R126 / R127 read nothing)", b, k,
                        i->id, o->reg, AGX3_NUM_GPRS - 1);
               ok = false;
            } else if (reg[v] != ~0u && reg[v] != o->reg - o->off) {
               snprintf(err, errsz,
                        "block %u instr %u (op%u): value v%u is in R%u here and in R%u elsewhere (every definition and read of one value, "
                        "a phi web included, must use one register)", b, k, i->id, v, o->reg - o->off, reg[v]);
               ok = false;
            } else {
               reg[v] = o->reg - o->off;
               unsigned c = agx3_vreg_class(f, v);
               unsigned start = (o->reg - o->off) * 2 + (f->vhalf ? f->vhalf[v] : 0);
               if (start % agx3_rclass_align(c) || start + agx3_rclass_size(c) > NHALVES) {
                  snprintf(err, errsz, "block %u instr %u (op%u): v%u (class %u) is placed at R%u: not aligned / outside the register file",
                           b, k, i->id, v, c, o->reg - o->off);
                  ok = false;
               }
            }
         }
      }
   if (!ok) {
      free(reg);
      return false;
   }
   struct agx3_live L = agx3_compute_liveness(f);
   for (unsigned v = 0; v < nv && ok; v++)
      if (bs_get(&L.in[0], v)) {
         snprintf(err, errsz, "value v%u (R%u) is read before it is defined on some path from the entry", v, reg[v]);
         ok = false;
      }
   for (unsigned b = 0; b < f->nblocks && ok; b++) {
      const struct agx3_block *blk = &f->blocks[b];
      struct bs live = bs_new(nv + 1);
      bs_copy(&live, &L.out[b]);
      for (int k = (int)blk->n - 1; k >= 0 && ok; k--) {
         const struct agx3_instr *i = &blk->ins[k];
         struct rw r;
         rw_of(i, &r);
         for (unsigned e = 0; e < r.n && ok; e++) {
            if (!r.e[e].is_dst)
               continue;
            unsigned d = r.e[e].v;
            for (unsigned u = 0; u < nv && ok; u++)
               if (u != d && bs_get(&live, u) && reg[u] != ~0u && reg[d] != ~0u && overlap(f, reg, f->vhalf, d, u)) {
                  snprintf(err, errsz,
                           "block %u instr %u (op%u): v%u is written to R%u while v%u, which is still needed later, lives in R%u "
                           "(two live values in one register)", b, k, i->id, d, reg[d], u, reg[u]);
                  ok = false;
               }
            for (unsigned e2 = 0; e2 < r.n && ok; e2++)
               if (r.e[e2].is_dst && r.e[e2].v != d && overlap(f, reg, f->vhalf, d, r.e[e2].v)) {
                  snprintf(err, errsz, "block %u instr %u (op%u): two destinations share R%u", b, k, i->id, reg[d]);
                  ok = false;
               }
         }
         for (unsigned e = 0; e < r.n; e++)
            if (r.e[e].is_dst)
               bs_clr(&live, r.e[e].v);
         for (unsigned e = 0; e < r.n; e++)
            if (!r.e[e].is_dst)
               bs_set(&live, r.e[e].v);
      }
      bs_free(&live);
   }
   agx3_free_liveness(&L, f->nblocks);
   free(reg);
   return ok;
}

/* Trivial register allocation (design D5, S1/S2): one physical register per virtual register,
 * in order of first appearance, R0..R125. Correct by construction; fails cleanly above R125. */
#include <stdlib.h>
#include <string.h>
#include "agx3_ir.h"

struct ra_ctx {
   struct agx3_func *f;
   unsigned next;
   bool over;
};

static void ra_cb(struct agx3_instr *i, unsigned opi, bool is_dst, bool is_data, void *p)
{
   (void)is_dst;
   (void)is_data;
   struct ra_ctx *c = p;
   struct agx3_op *o = &i->ops[opi];
   if (c->f->reg[o->v] == ~0u) {
      unsigned cls = agx3_vreg_class(c->f, o->v), n = agx3_rclass_size(cls) / 2, al = agx3_rclass_align(cls) / 2;
      if (n < 1)
         n = 1;
      if (al > 1)
         c->next = (c->next + al - 1) / al * al;
      if (c->next + n > AGX3_NUM_GPRS) {
         c->over = true;
         return;
      }
      c->f->reg[o->v] = c->next;
      c->next += n;
   }
   o->reg = c->f->reg[o->v] + o->off;
}

bool agx3_ra_trivial(struct agx3_func *f, char *err, size_t errsz)
{
   free(f->reg);
   f->reg = malloc((f->nvregs + 1) * sizeof(unsigned));
   for (unsigned v = 0; v <= f->nvregs; v++)
      f->reg[v] = ~0u;
   struct ra_ctx c = {f, 0, false};
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++)
         agx3_foreach_reg(&f->blocks[b].ins[k], ra_cb, &c);
   if (c.over) {
      snprintf(err, errsz,
               "register pressure: the kernel needs more than %d registers (trivial allocation "
               "uses one register per value; spilling is stage S6)", AGX3_NUM_GPRS);
      return false;
   }
   f->num_gprs = c.next;
   return true;
}

/* IMGSTORE.md 6: the uniform staging words an instruction writes or reads as a window: (first word, words); the staging copies (op612 / op14741 / op14745 to U), the coordinate window of
 * the texture reads (op16349 / op16413 / op16445 / op15677, operand 11) and the window of the image store (op11840, operand 5) */
static bool ustage_span(const struct agx3_instr *i, unsigned *u, unsigned *n)
{
   const struct agx3_op *o = NULL;
   if (((i->id == 612 && i->nops == 5) || (i->id == 14741 && i->nops == 8) || (i->id == 14745 && i->nops == 9) || (i->id == 14746 && i->nops == 10) || (i->id == 1574 && i->nops == 8)) && i->ops[0].kind == OPK_UNI) {
      *u = i->ops[0].v;
      *n = 1;
      return true;
   }
   if ((i->id == 16349 || i->id == 16413 || i->id == 16445 || i->id == 15677 || i->id == 15581) && i->nops == 13)
      o = &i->ops[11];
   else if ((i->id == 15693 || i->id == 15597 || i->id == 16461 || i->id == 16257) && i->nops == 14)       /* GG2B: 15597 / 16461 (array shadow / array Load: the half operand 3 is the layer);  section 19: the window is operand 12 (operand 3 is the bias half, inside the /16 window) */
      o = &i->ops[12];
   else if (i->id == 11840 && i->nops == 10)
      o = &i->ops[5];
   if (!o || o->kind != OPK_UNI)
      return false;
   *u = o->v;
   *n = (unsigned)(o->imm / 4);
   return true;
}

void agx3_fill_info(const struct agx3_func *f, struct agx3_shader_info *info)
{
   unsigned n = 0, nbuf = 0, uend = 0;
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++) {
         const struct agx3_instr *i = &f->blocks[b].ins[k];
         unsigned su, sn;
         if (i->id != AGX3_ID_LABEL && !agx3_is_pseudo(i->id))
            n++;
         if (ustage_span(i, &su, &sn) && su + sn > uend)
            uend = su + sn;
         const struct agx3_opinfo *oi = agx3_opinfo(i->id);
         for (unsigned q = 0; oi && q < i->nops && oi->pattern[q]; q++)
            if (oi->pattern[q] == 'B' && i->ops[q].kind == OPK_UNI && i->id != 606) {      /* a buffer base: U(2k)/8 (op606 = an argument word: S6) */
               unsigned slot = i->ops[q].v / 2;
               if (slot + 1 > nbuf)
                  nbuf = slot + 1;
            }
      }
   info->cs_pairs = f->cs_pairs;
   info->ustage_end = uend;
   info->load_smp = f->load_smp;
   {
      unsigned np = (f->cs_pairs & 1) + (f->cs_pairs >> 1 & 1) + (f->cs_pairs >> 2 & 1);
      if (np > nbuf)
         nbuf = np;                 /* E1: the descriptor pairs are pointer-table slots too */
   }
   if (f->arr_slot && f->arr_slot > nbuf)
      nbuf = f->arr_slot;           /* section 15: the array clamp words are a pointer-table slot of their own */
   info->cs_arr_slot = f->arr_slot;
   info->cs_img_slot = f->img_slot, info->cs_img_nwords = f->img_nwords;
   if (f->img_slot && f->img_slot - 1 + (f->img_nwords + 1) / 2 > nbuf)
      nbuf = f->img_slot - 1 + (f->img_nwords + 1) / 2;       /* UAVATOM1: the handle words are pointer-table slots of their own */
   info->nbuf = nbuf;
   info->frame_words = f->frame_words;
   info->nspill_webs = f->nspill_webs, info->nspill_stores = f->nspill_stores, info->nspill_reloads = f->nspill_reloads, info->nslot_words = f->nslot_words;
   info->args_uniform_src = f->args_usrc;
   info->arg_first_slot = f->arg_first_slot, info->arg_words = f->arg_words;
   info->rawmask = 0;
   if (f->arg_words) {
      for (unsigned k = f->arg_first_slot; k < f->arg_first_slot + (f->arg_words + 1) / 2; k++)
         info->rawmask |= 1u << k;
      if (f->arg_first_slot + (f->arg_words + 1) / 2 > info->nbuf)
         info->nbuf = f->arg_first_slot + (f->arg_words + 1) / 2;
   }
   info->tgmem_bytes = 0;
   info->uses_barrier = false;
   info->num_gprs = f->num_gprs;
   info->ninstr = n;
}

/* S5: the pseudo instructions become code. QBUILD tuple, s0 .. sn-1  ->  n copies `op11079 tuple.k, #0, #0, s_k, #0` (the only move with hardware precedent, as for phi copies;
 * g3_ld128 shows the same assembly of a quad from component results). Runs after allocation and before the last-use pass. */
void agx3_lower_pseudo(struct agx3_func *f)
{
   for (unsigned b = 0; b < f->nblocks; b++) {
      struct agx3_block *blk = &f->blocks[b];
      unsigned extra = 0;
      for (unsigned k = 0; k < blk->n; k++)
         if (blk->ins[k].id == AGX3_ID_QBUILD)
            extra += blk->ins[k].nops;
      if (!extra)
         continue;
      struct agx3_instr *out = malloc((blk->n + extra + 1) * sizeof(*out));
      unsigned w = 0;
      for (unsigned k = 0; k < blk->n; k++) {
         struct agx3_instr *i = &blk->ins[k];
         if (i->id != AGX3_ID_QBUILD) {
            out[w++] = *i;
            continue;
         }
         unsigned n = i->ops[0].ntup;
         for (unsigned q = 0; q < n; q++) {
            struct agx3_instr m;
            memset(&m, 0, sizeof m);
            m.id = 11079;
            m.nops = 5;
            m.ops[0] = (struct agx3_op){.kind = OPK_DST, .v = i->ops[0].v, .off = q, .reg = i->ops[0].reg + q};
            m.ops[1] = OP_I(0);
            m.ops[2] = OP_I(0);
            m.ops[3] = i->ops[1 + q];
            m.ops[3].ntup = 0;
            m.ops[4] = OP_I(0);
            out[w++] = m;
         }
      }
      free(blk->ins);
      blk->ins = out;
      blk->n = w;
      blk->cap = blk->n + extra + 1;
   }
}
