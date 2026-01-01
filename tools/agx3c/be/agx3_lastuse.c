// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Liveness, the last-use modifier pass (design 6.2) and the validator.
 *
 * Rules (ISA reference 2):
 *  - the last read of a value carries #0x10 and the register reads 0 afterwards. A value read
 *    twice by one instruction gets #0x10 on both reads. A read by the instruction that
 *    redefines the register (non-SSA text) is a last use as well.
 *  - every other read of a source register carries #0x20 when the next reader is within 3
 *    instructions and the operand is not a memory index, else #0x00.
 *  - a store's data register has its last-use bit in the flags word (operand 1, bit 4).
 *  - the destination flags word gets no last-use or hint bits here.
 */
#include <stdlib.h>
#include <string.h>
#include "agx3_live.h"

#define LU_LAST 0x10
#define LU_NEAR 0x20
#define NREG 256   /* the validator tracks drops per physical register (S4: registers are shared between values) */

static bool reads_vreg(const struct agx3_instr *i, unsigned v)
{
   struct rw r;
   rw_of(i, &r);
   for (unsigned e = 0; e < r.n; e++)
      if (!r.e[e].is_dst && r.e[e].v == v)
         return true;
   return false;
}

#define MAXLOOPS 32

/* loop-live sets: pin[b] = union of live-in(header) of every loop whose body contains block b */
static struct bs *loop_pins(const struct agx3_func *f, const struct agx3_live *L, unsigned *hdr, unsigned *last, unsigned *nl)
{
   unsigned nv = f->nvregs + 1;
   struct bs *pin = calloc(f->nblocks, sizeof(struct bs));
   for (unsigned b = 0; b < f->nblocks; b++)
      pin[b] = bs_new(nv);
   *nl = agx3_find_loops(f, hdr, last, MAXLOOPS);
   if (*nl > MAXLOOPS)
      *nl = MAXLOOPS;
   for (unsigned q = 0; q < *nl; q++)
      for (unsigned b = hdr[q]; b <= last[q]; b++)
         bs_or(&pin[b], &L->in[hdr[q]]);
   return pin;
}

static void free_pins(struct bs *pin, unsigned nb)
{
   for (unsigned b = 0; b < nb; b++)
      bs_free(&pin[b]);
   free(pin);
}

void agx3_lastuse(struct agx3_func *f)
{
   struct agx3_live L = agx3_compute_liveness(f);
   unsigned lh[MAXLOOPS], ll[MAXLOOPS], nl;
   struct bs *pin = loop_pins(f, &L, lh, ll, &nl);
   for (unsigned b = 0; b < f->nblocks; b++) {
      struct agx3_block *blk = &f->blocks[b];
      struct bs live = bs_new(f->nvregs + 1);
      bs_copy(&live, &L.out[b]);
      for (int k = blk->n - 1; k >= 0; k--) {
         struct agx3_instr *i = &blk->ins[k];
         struct rw r;
         rw_of(i, &r);
         for (unsigned e = 0; e < r.n; e++) {
            if (r.e[e].is_dst)
               continue;
            unsigned v = r.e[e].v;
            /* "redefined": the instruction writes the register this read comes from (S4: a different value of the allocation may
             * take over the register; the hardware kernels show `rd = rd + x` with #0x10 on the read in both cases) */
            bool redefined = false;
            for (unsigned d = 0; d < r.n; d++) {
               const struct agx3_op *dop = &i->ops[r.e[d].opi], *sop = &i->ops[r.e[e].opi];
               /* s1a: a write of the OTHER half of the register (RH written, RL read) does not redefine what is read: the capture fs_front reads R0L twice with the
                * first icmp writing R0H; a drop there would zero the half the second icmp still needs */
               bool halves_overlap = !dop->half || !sop->half || dop->half == sop->half;
               redefined |= r.e[d].is_dst && dop->reg == sop->reg && halves_overlap;
            }
            /* design 6.2 / hardware fact: a value live at a loop header never gets the last-use
             * bit inside the loop (it hung the hardware), unless this very instruction redefines it. Dropping is
             * only an optimisation, so "never" is always safe. The drops come back after the loop exit. */
            bool last = (!bs_get(&live, v) && !bs_get(&pin[b], v)) || redefined;
            /* fix pass 1 (--precedent=strict): no passed kernel drops the index register of an asynchronous device load (109 kernels with op13555: always #0x0; ISA reference 4:
             * address / index operands #0x00; the threadgroup loads op13231 drop it: g3_tg_rev_i, so those keep the rule); dropping is only an optimisation, so the index of a load is never dropped unless the same instruction overwrites it */
            if (!agx3_opts.precedent_off && !agx3_opts.precedent_replay && last && !redefined && !r.e[e].is_data && agx3_is_producer_load(i->id) && i->id != 13231 && i->id != 13237 && i->id != 13249 && i->id != 13273 && agx3_is_mem_index(i, r.e[e].opi))
               last = false;
            unsigned mi = agx3_mod_index(i, r.e[e].opi, r.e[e].is_data);
            uint64_t m = i->ops[mi].imm & ~(uint64_t)(LU_LAST | LU_NEAR);
            if (last) {
               m |= LU_LAST;
            } else if (!agx3_opts.no_near_hint && !r.e[e].is_data && !agx3_is_mem_index(i, r.e[e].opi) && i->id != AGX3_ID_STSTACK && i->id != 12636 && i->id != 12668 && i->id != 12669 && i->id != 13965 && i->id != 13973 && i->id != 13989 && i->id != 13997 && i->id != 14021) {   /* MSCOLOR2: the coverage half of the multisample colour stores never carries the near hint (oracle m2 / m4 s4: #0x0, #0x10 on the last read) */   /* section 17: no threadgroup-atomic row has the near hint on its index or data */   /* k25 fix: a forwarded stack store (value read again after it) carries #0x0, not the unprecedented near hint #0x20 */
               for (unsigned j = k + 1; j < blk->n && j <= (unsigned)k + 3; j++)
                  if (reads_vreg(&blk->ins[j], v)) {
                     m |= LU_NEAR;
                     break;
                  }
            }
            i->ops[mi].imm = m;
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
   if (agx3_opts.test_bad_drop == 1) {
      /* test hook (never set by the driver unless asked): the mutation of the S2 negative test. Put #0x10 on the first
       * read of every loop-live value inside its loop: the second trip reads 0, like the kernels that hung. */
      for (unsigned q = 0; q < nl; q++) {
         bool *hit = calloc(f->nvregs + 1, 1);
         for (unsigned b = lh[q]; b <= ll[q]; b++)
            for (unsigned k = 0; k < f->blocks[b].n; k++) {
               struct agx3_instr *i = &f->blocks[b].ins[k];
               struct rw r;
               rw_of(i, &r);
               for (unsigned e = 0; e < r.n; e++) {
                  unsigned v = r.e[e].v;
                  if (r.e[e].is_dst || hit[v] || !bs_get(&L.in[lh[q]], v))
                     continue;
                  hit[v] = true;
                  for (unsigned g = 0; g < r.n; g++)
                     if (!r.e[g].is_dst && r.e[g].v == v)
                        i->ops[agx3_mod_index(i, r.e[g].opi, r.e[g].is_data)].imm |= LU_LAST;
               }
            }
         free(hit);
      }
   }
   free_pins(pin, f->nblocks);
   agx3_free_liveness(&L, f->nblocks);
}

/* The validator recomputes what a #0x10 read does on every control-flow path (S4: per PHYSICAL register, since values share
 * registers): a register that a read dropped must not be read again before any instruction writes it (this also covers the loop rule of
 * design 6.2: a value live around a back edge must not be dropped inside the loop). */
bool agx3_validate_lastuse(const struct agx3_func *f, char *err, size_t errsz)
{
   unsigned nb = f->nblocks, nv = f->nvregs + 1;
   struct bs *in = calloc(nb, sizeof(struct bs)), *out = calloc(nb, sizeof(struct bs));
   for (unsigned b = 0; b < nb; b++) {
      in[b] = bs_new(NREG);
      out[b] = bs_new(NREG);
   }
   bool ok = true;
   /* the loop rule of design 6.2, stated on its own (the dataflow below would also catch the second trip). On a final listing (validate FILE) the numbers are physical registers and
    * liveness by number merges the values of one register: a read whose register was WRITTEN earlier in the loop body (layout order) reads a value of this iteration, not the one that is
    * live at the header, and is not reported (review: k4 k25); the dataflow below stays exact for every other case. */
   {
      struct agx3_live LV = agx3_compute_liveness(f);
      unsigned lh[MAXLOOPS], ll[MAXLOOPS], nl;
      struct bs *pin = loop_pins(f, &LV, lh, ll, &nl);
      for (unsigned q = 0; q < nl && ok; q++)
         for (unsigned b = lh[q]; b <= ll[q] && ok; b++)
            for (unsigned k = 0; k < f->blocks[b].n && ok; k++) {
               const struct agx3_instr *i = &f->blocks[b].ins[k];
               struct rw r;
               rw_of(i, &r);
               for (unsigned e = 0; e < r.n && ok; e++) {
                  if (r.e[e].is_dst || r.e[e].v >= nv || !bs_get(&LV.in[lh[q]], r.e[e].v))
                     continue;
                  bool redef = false;
                  for (unsigned d = 0; d < r.n; d++)
                     redef |= r.e[d].is_dst && i->ops[r.e[d].opi].reg == i->ops[r.e[e].opi].reg;
                  bool written_before = false;
                  if (agx3_opts.listing_mode)
                     for (unsigned bb = lh[q]; bb <= b && !written_before; bb++)
                        for (unsigned kk = 0; kk < (bb == b ? k : f->blocks[bb].n) && !written_before; kk++) {
                           struct rw r2;
                           rw_of(&f->blocks[bb].ins[kk], &r2);
                           for (unsigned d = 0; d < r2.n; d++)
                              written_before |= r2.e[d].is_dst && f->blocks[bb].ins[kk].ops[r2.e[d].opi].reg == i->ops[r.e[e].opi].reg;
                        }
                  unsigned mi = agx3_mod_index(i, r.e[e].opi, r.e[e].is_data);
                  if ((i->ops[mi].imm & LU_LAST) && !redef && !written_before) {
                     snprintf(err, errsz,
                              "block %u instr %u (op%u): last-use read of R%u inside a loop, but the value is live at the loop header, "
                              "so the next trip reads it after a last-use read dropped it (hardware fact: this hung the hardware)", b, k, i->id, i->ops[r.e[e].opi].reg);
                     ok = false;
                  }
               }
            }
      free_pins(pin, f->nblocks);
      agx3_free_liveness(&LV, f->nblocks);
   }
   for (unsigned pass = 0; pass < 2 && ok; pass++) {
      /* pass 0 iterates the "dropped" sets to a fixed point, pass 1 reports */
      bool ch = true;
      while (ch || pass == 1) {
         ch = false;
         for (unsigned b = 0; b < nb && ok; b++) {
            struct bs d = bs_new(NREG);
            bs_copy(&d, &in[b]);
            for (unsigned k = 0; k < f->blocks[b].n && ok; k++) {
               const struct agx3_instr *i = &f->blocks[b].ins[k];
               struct rw r;
               rw_of(i, &r);
               for (unsigned e = 0; e < r.n; e++) {
                  if (r.e[e].v >= nv) {
                     snprintf(err, errsz, "block %u instr %u: virtual register out of range", b, k);
                     ok = false;
                     break;
                  }
                  const struct agx3_op *o = &i->ops[r.e[e].opi];
                  if (o->reg >= AGX3_NUM_GPRS) {
                     snprintf(err, errsz, "block %u instr %u: R%u is not a usable register (R0..R125)", b, k, o->reg);
                     ok = false;
                     break;
                  }
                  if (r.e[e].is_dst)
                     continue;
                  for (unsigned j = 0; pass == 1 && j < (o->ntup ? o->ntup : 1); j++)       /* every member of a pair / quad (store data, load result) */
                     if (o->reg + j < NREG && bs_get(&d, o->reg + j)) {
                        snprintf(err, errsz,
                                 "block %u instr %u (op%u): read of R%u after a last-use read dropped it",
                                 b, k, i->id, o->reg + j);
                        ok = false;
                        break;
                     }
                  if (!ok)
                     break;
               }
               if (!ok)
                  break;
               /* drops of this instruction: consistent over its reads, then applied */
               for (unsigned e = 0; e < r.n; e++) {
                  if (r.e[e].is_dst)
                     continue;
                  unsigned mi = agx3_mod_index(i, r.e[e].opi, r.e[e].is_data);
                  bool drop = i->ops[mi].imm & LU_LAST;
                  for (unsigned g = 0; g < r.n; g++) {
                     if (r.e[g].is_dst || i->ops[r.e[g].opi].reg != i->ops[r.e[e].opi].reg)
                        continue;
                     unsigned mg = agx3_mod_index(i, r.e[g].opi, r.e[g].is_data);
                     if (((i->ops[mg].imm & LU_LAST) != 0) != drop && pass == 1) {
                        snprintf(err, errsz,
                                 "block %u instr %u (op%u): R%u is read twice and only one read carries the last-use bit",
                                 b, k, i->id, i->ops[r.e[e].opi].reg);
                        ok = false;
                     }
                  }
                  if (drop)
                     for (unsigned j = 0; j < (i->ops[r.e[e].opi].ntup ? i->ops[r.e[e].opi].ntup : 1); j++)
                        bs_set(&d, i->ops[r.e[e].opi].reg + j);
               }
               for (unsigned e = 0; e < r.n; e++)
                  if (r.e[e].is_dst)
                     for (unsigned j = 0; j < (i->ops[r.e[e].opi].ntup ? i->ops[r.e[e].opi].ntup : 1); j++)
                        bs_clr(&d, i->ops[r.e[e].opi].reg + j);
            }
            if (ok && pass == 0) {
               ch |= bs_or(&out[b], &d);
               for (unsigned s = 0; s < f->blocks[b].nsucc; s++)
                  ch |= bs_or(&in[f->blocks[b].succ[s]], &out[b]);
            }
            bs_free(&d);
         }
         if (pass == 1)
            break;
      }
   }
   for (unsigned b = 0; b < nb; b++) {
      bs_free(&in[b]);
      bs_free(&out[b]);
   }
   free(in);
   free(out);
   return ok;
}
