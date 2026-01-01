// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S7: peepholes on the linear instruction stream (after instruction selection, before the control-flow structure is built), each behind a switch.
 *
 *   agx3_opts.peep            PEEP_* bits, shapes that have a hardware-passed precedent (the shape census of tests/test_s7_peep.py proves it per id + condition code):
 *     PEEP_CMP    `op12297 Rt = (a cc b) ? 1 : 0` + `op11169 FLAG0 = (Rt >u 0 | Rt == 0)` with Rt used once -> one compare into the flag:
 *                 op11170 FLAG0 = (a cc b) with cc c / d / e (cf_cmp_*, cf_loop_*), op11169 FLAG0 = (a cc imm) with cc 9 / a / c / e (cf_nest*, cf_if_*, cf_loop_*);
 *                 the constant is read from its single-definition ldimm, which is dropped when nothing else reads it
 *     PEEP_IMM    shift by a constant: op15312 + ldimm -> op15311 (g3_i8_sx), op16959 + ldimm -> op16957 (g3_i8_sx)
 *   agx3_opts.peep_unproven   PEEP_* bits, NO hardware precedent in any hardware-passed kernel (kept off; listed as "no precedent"):
 *     PEEP_IMM    op17166 + ldimm -> op17165 (lshr by an immediate), op12592 + ldimm <= 255 -> op12591 (a - imm8): both only in replays / the ISA reference
 *     PEEP_MOD    fneg (xor 0x80000000) / fabs (and 0x7fffffff) feeding a fadd / fmul / ffma source -> source modifier #0x2 / #0x4 (only fadd source 2 `|0x2` = kernel fsub has precedent,
 *                 and that one the instruction selection already does)
 * The operand of the pass is the pre-RA IR: virtual registers with one definition each except the phi copies, so a register with one definition and one use is a temporary. */
#include <stdlib.h>
#include <string.h>
#include "agx3_ir.h"

struct pctx {
   struct agx3_func *f;
   struct agx3_instr *ins;
   unsigned n;
   unsigned *ndef, *nuse, *defi;
   bool *dead;
   unsigned nfused, nimm, nimm_unproven, nmod, ncse, nskip, nfimm, niimm, ncopy, ndce;
};

static void cb_count(struct agx3_instr *i, unsigned opi, bool is_dst, bool is_data, void *ctx)
{
   struct pctx *p = ctx;
   unsigned v = i->ops[opi].v;
   if (v >= p->f->nvregs)
      return;
   if (is_dst)
      p->ndef[v]++, p->defi[v] = (unsigned)(i - p->ins);
   else
      p->nuse[v]++;
}

static void cb_unuse(struct agx3_instr *i, unsigned opi, bool is_dst, bool is_data, void *ctx)
{
   struct pctx *p = ctx;
   if (is_dst) {
      if (p->ndef[i->ops[opi].v])
         p->ndef[i->ops[opi].v]--;
   } else if (p->nuse[i->ops[opi].v])
      p->nuse[i->ops[opi].v]--;
}

static void recount(struct pctx *p)
{
   memset(p->ndef, 0, (p->f->nvregs + 1) * sizeof(unsigned));
   memset(p->nuse, 0, (p->f->nvregs + 1) * sizeof(unsigned));
   for (unsigned i = 0; i < p->n; i++)
      if (!p->dead[i])
         agx3_foreach_reg(&p->ins[i], cb_count, p);
}

static void kill(struct pctx *p, unsigned i)
{
   if (p->dead[i])
      return;
   p->dead[i] = true;
   agx3_foreach_reg(&p->ins[i], cb_unuse, p);
}

static bool is_const_def(struct pctx *p, unsigned v, uint32_t *k)
{
   if (v >= p->f->nvregs || p->ndef[v] != 1)
      return false;
   struct agx3_instr *d = &p->ins[p->defi[v]];
   if (p->dead[p->defi[v]])
      return false;
   if (d->id == 12715 && d->ops[2].kind == OPK_IMM) {
      *k = (uint32_t)d->ops[2].imm;
      return true;
   }
   if (d->id == 574) {
      *k = 0;
      return true;
   }
   return false;
}

/* drop the ldimm of v when nothing reads it any more */
static void drop_const(struct pctx *p, unsigned v)
{
   uint32_t k;
   if (p->nuse[v] == 0 && is_const_def(p, v, &k))
      kill(p, p->defi[v]);
}

static bool plain_src(const struct agx3_op *o) { return o->kind == OPK_SRC && !o->half && !o->off && !o->ntup; }

static bool is_cf(const struct agx3_instr *i) { return agx3_is_cf_id(i->id) || i->id == AGX3_ID_LABEL; }

/* nothing between instruction j and i (exclusive) redefines register v, and no control flow either */
static bool stable_between(struct pctx *p, unsigned j, unsigned i, unsigned v)
{
   for (unsigned k = j + 1; k < i; k++) {
      if (p->dead[k])
         continue;
      if (is_cf(&p->ins[k]))
         return false;
      const struct agx3_opinfo *oi = agx3_opinfo(p->ins[k].id);
      if (!oi)
         return false;
      for (unsigned q = 0; q < p->ins[k].nops && oi->pattern[q]; q++)
         if (oi->pattern[q] == 'd' && p->ins[k].ops[q].v == v)
            return false;
   }
   return true;
}

static void set_base(struct agx3_instr *i)
{
   const struct agx3_opinfo *oi = agx3_opinfo(i->id);
   i->ops[agx3_flags_index(i)].imm |= oi->base_flags;
}

/* condition codes of op12297 / op11169 / op11170: 9 ltu, a gtu, c eq, d lts, e gts */
static bool imm_form(unsigned cc, bool neg, uint32_t k, unsigned *cc2, uint32_t *k2)
{
   if (!neg) {
      switch (cc) {
      case 0xc: case 0x9: case 0xa: *cc2 = cc; *k2 = k; return k <= 0xff;
      case 0xe: *cc2 = cc; *k2 = k; return k <= 0x7f;
      default: return false;                      /* lts: no 11169 precedent */
      }
   }
   switch (cc) {
   case 0xc: if (k) return false; *cc2 = 0xa; *k2 = 0; return true;                     /* a != 0  =  a >u 0 */
   case 0x9: if (!k || k > 0x100) return false; *cc2 = 0xa; *k2 = k - 1; return true;    /* a >=u k  =  a >u k-1 */
   case 0xa: if (k + 1 > 0xff) return false; *cc2 = 0x9; *k2 = k + 1; return true;       /* a <=u k  =  a <u k+1 */
   case 0xd: if (!k || k > 0x80) return false; *cc2 = 0xe; *k2 = k - 1; return true;     /* a >=s k  =  a >s k-1 */
   default: return false;
   }
}

static unsigned mirror(unsigned cc)      /* (k cc a) -> (a cc' k) */
{
   switch (cc) {
   case 0x9: return 0xa;
   case 0xa: return 0x9;
   case 0xd: return 0xe;
   case 0xe: return 0xd;
   default: return cc;
   }
}

static void fuse_compares(struct pctx *p)
{
   for (unsigned i = 0; i < p->n; i++) {
      struct agx3_instr *fl = &p->ins[i];
      if (p->dead[i] || fl->id != 11169 || fl->nops != 6 || !plain_src(&fl->ops[3]))
         continue;
      unsigned cc = (unsigned)fl->ops[2].imm, t = fl->ops[3].v;
      if ((cc != 0xa && cc != 0xc) || fl->ops[5].imm != 0 || fl->ops[4].imm != 0 || fl->ops[0].v != 0)
         continue;
      if (t >= p->f->nvregs || p->ndef[t] != 1 || p->nuse[t] != 1)
         continue;
      unsigned j = p->defi[t];
      struct agx3_instr *c = &p->ins[j];
      if (j >= i || p->dead[j] || c->id != 12297 || c->nops != 9 || !plain_src(&c->ops[3]) || !plain_src(&c->ops[5]))
         continue;
      bool swap = c->ops[7].imm == 0 && c->ops[8].imm == 1;
      if (!swap && !(c->ops[7].imm == 1 && c->ops[8].imm == 0))
         continue;
      unsigned ccc = (unsigned)c->ops[2].imm, a = c->ops[3].v, b = c->ops[5].v;
      bool neg = swap ^ (cc == 0xc);              /* the flag is (Rt != 0) for cc a and (Rt == 0) for cc c */
      if (c->ops[4].imm || c->ops[6].imm || !stable_between(p, j, i, a) || !stable_between(p, j, i, b))
         continue;
      uint32_t ka = 0, kb = 0;
      bool ca = is_const_def(p, a, &ka), cb = is_const_def(p, b, &kb);
      struct agx3_instr n;
      memset(&n, 0, sizeof n);
      unsigned cc2 = 0, regs = ~0u;
      uint32_t k2 = 0;
      bool ok = false;
      if (cb && !ca && imm_form(ccc, neg, kb, &cc2, &k2)) {
         ok = true, regs = a;
      } else if (ca && !cb && imm_form(mirror(ccc), neg, ka, &cc2, &k2)) {
         ok = true, regs = b;
      }
      if (ok) {
         n.id = 11169;
         n.nops = 6;
         n.ops[0] = OP_F(0);
         n.ops[1] = OP_I(0);
         n.ops[2] = OP_I(cc2);
         n.ops[3] = OP_S(regs);
         n.ops[4] = OP_I(0);
         n.ops[5] = OP_I(k2);
      } else if (!ca && !cb && !neg && (ccc == 0xc || ccc == 0xd || ccc == 0xe)) {
         n.id = 11170;
         n.nops = 7;
         n.ops[0] = OP_F(0);
         n.ops[1] = OP_I(0);
         n.ops[2] = OP_I(ccc);
         n.ops[3] = OP_S(a);
         n.ops[4] = OP_I(0);
         n.ops[5] = OP_S(b);
         n.ops[6] = OP_I(0);
      } else
         continue;
      set_base(&n);
      kill(p, j);                                  /* drops the compare's reads (and Rt's definition) */
      p->ins[i] = n;
      p->nuse[t] = 0;
      agx3_foreach_reg(&p->ins[i], cb_count, p);   /* defi of fresh instruction not needed (no dst) */
      if (cb)
         drop_const(p, b);
      if (ca)
         drop_const(p, a);
      p->nfused++;
   }
}


/* Rt = (x != 0) (op12297 cc c with the immediates swapped, the other operand the constant 0) whose every reader only asks "Rt == 0" or "Rt != 0"
 * (op11169 cc a / c with imm 0, the condition of op12290): the readers test x itself. Saves the compare and the zero (k09: `if (a & 1)` with an else). */
static void elide_ne_zero(struct pctx *p)
{
   for (unsigned j = 0; j < p->n; j++) {
      struct agx3_instr *c = &p->ins[j];
      bool flip = c->nops == 9 && c->ops[7].imm == 1 && c->ops[8].imm == 0;       /* fix pass 1: Rt = (x == 0) with the result immediates #1, #0: the readers test x with the opposite sense */
      if (p->dead[j] || c->id != 12297 || c->nops != 9 || c->ops[2].imm != 0xc || !((c->ops[7].imm == 0 && c->ops[8].imm == 1) || flip) || !plain_src(&c->ops[3]) || !plain_src(&c->ops[5]))
         continue;
      unsigned t = c->ops[0].v, x = c->ops[3].v, z = c->ops[5].v;
      uint32_t k;
      if (c->ops[4].imm || c->ops[6].imm || p->ndef[t] != 1 || p->ndef[x] != 1 || !is_const_def(p, z, &k) || k != 0 || p->nuse[t] == 0)
         continue;
      unsigned nfound = 0;
      bool ok = true;
      for (unsigned i = j + 1; i < p->n && ok; i++) {
         struct agx3_instr *u = &p->ins[i];
         if (p->dead[i])
            continue;
         for (unsigned q = 0; q < u->nops; q++) {
            if (u->ops[q].kind != OPK_SRC || u->ops[q].v != t)
               continue;
            bool zt = (u->id == 11169 && q == 3 && u->nops == 6 && (u->ops[2].imm == 0xa || u->ops[2].imm == 0xc) && u->ops[5].imm == 0 && u->ops[4].imm == 0 && plain_src(&u->ops[3])) ||
                      (!flip && u->id == 12290 && q == 3 && u->nops == 10 && u->ops[2].imm == 0xc && u->ops[5].imm == 0 && plain_src(&u->ops[3]));      /* op12290 has the code c only: no flip */
            if (zt)
               nfound++;
            else
               ok = false;
         }
      }
      if (!ok || nfound != p->nuse[t])
         continue;
      for (unsigned i = j + 1; i < p->n; i++) {
         struct agx3_instr *u = &p->ins[i];
         if (!p->dead[i] && u->id != 0 && (u->id == 11169 || u->id == 12290) && u->ops[3].kind == OPK_SRC && u->ops[3].v == t) {
            u->ops[3].v = x;
            if (flip && u->id == 11169)
               u->ops[2].imm = u->ops[2].imm == 0xa ? 0xc : 0xa;
         }
      }
      p->nuse[x] += p->nuse[t];
      p->nuse[t] = 0;
      kill(p, j);
      drop_const(p, z);
      p->nfused++;
   }
}

/* region-local common subexpressions: an instruction equal to an earlier one of the same control-flow-free span (same id, same sources, same immediates) is dropped and its
 * users read the earlier result. Every shape stays one that was already emitted. Sources and results must have one definition each (no phi variables). */
static bool pure_id(unsigned id)
{
   switch (id) {
   case 12715: case 574: case 443: case 14496: case 17880: case 11082: case 11079: case 12592: case 11756: case 11757: case 15312: case 17166: case 16959: case 15311: case 17165:
   case 16957: case 12591: case 12297: case 12290: case 1020: case 3312: case 2212: case 10605: case 12104: case 10225: case 3680: case 3872: case 1294: case 2592: case 3808: case 3824: case 3840: case 3792: case 4000: case 10692: case 2549: case 2558: case 12622:
   case 1028: case 3320: case 2214: case 2220: case 2222: case 442: case 14495: case 17879: case 12589:
      return true;
   default:
      return false;
   }
}

static bool same_instr(const struct agx3_instr *a, const struct agx3_instr *b, const unsigned *rn)
{
   if (a->id != b->id || a->nops != b->nops)
      return false;
   for (unsigned q = 0; q < a->nops; q++) {
      const struct agx3_op *x = &a->ops[q], *y = &b->ops[q];
      if (x->kind != y->kind)
         return false;
      if (x->kind == OPK_IMM) {
         if (x->imm != y->imm)
            return false;
      } else if (x->kind == OPK_SRC) {
         if (rn[x->v] != rn[y->v] || x->half != y->half || x->off != y->off || x->ntup != y->ntup)
            return false;
      } else if (x->kind != OPK_DST)
         return false;
   }
   return true;
}

static bool pinned(const struct agx3_func *f, unsigned v);

/* INTEGRATION.md 029: a value pinned to a register (an output of the vertex epilogue, `ov[k]` = copy into agx3_vabi.out[k].reg) is never merged with another: two outputs that copy the same value
 * (gpubench vs_draw: gl_Position.w and COLOR.w both 1.0) are two copies into two registers; merged, one VUSE operand named the other register's value and the second register was never written
 * (many_draws_10k alpha 0). */
static void cse_regions(struct pctx *p)
{
   unsigned nv = p->f->nvregs;
   unsigned *rn = malloc((nv + 1) * sizeof(unsigned));
   for (unsigned v = 0; v <= nv; v++)
      rn[v] = v;
   unsigned start = 0, ncse = 0;
   /* S5W1 (dispatch_indirect, AGX3C_GG_CSATOM): a device atomic never reads one register in two source operands (InterlockedAdd(x, 1): index 1 and data 1 were one merged constant,
    * and the data read returned 0 on hardware, even without the last-use bit): the source values of one atomic are never merged with each other */
   unsigned (*fb)[2] = NULL, nfb = 0, cfb = 0;
   for (unsigned i = 0; i < p->n; i++) {
      const struct agx3_instr *a = &p->ins[i];
      if (p->dead[i] || (a->id != 10914 && a->id != 10962 && a->id != 10963 && a->id != 10915))
         continue;
      for (unsigned x = 0; x < a->nops; x++)
         for (unsigned y = x + 1; y < a->nops; y++)
            if (a->ops[x].kind == OPK_SRC && a->ops[y].kind == OPK_SRC && a->ops[x].v != a->ops[y].v) {
               if (nfb == cfb)
                  fb = realloc(fb, (cfb = cfb ? cfb * 2 : 16) * sizeof *fb);
               fb[nfb][0] = a->ops[x].v;
               fb[nfb][1] = a->ops[y].v;
               nfb++;
            }
   }
   for (unsigned i = 0; i < p->n; i++) {
      struct agx3_instr *u = &p->ins[i];
      if (p->dead[i])
         continue;
      if (is_cf(u)) {
         start = i + 1;
         continue;
      }
      if (!pure_id(u->id))
         continue;
      unsigned dst = ~0u;
      bool ok = true;
      for (unsigned q = 0; q < u->nops && ok; q++) {
         const struct agx3_op *o = &u->ops[q];
         if (o->kind == OPK_DST) {
            if (dst != ~0u || o->half || o->off || o->ntup || p->ndef[o->v] != 1)
               ok = false;
            dst = o->v;
         } else if (o->kind == OPK_SRC) {
            if (o->half && u->id != 16959)
               ok = false;
            if (p->ndef[rn[o->v]] != 1)         /* a source that an earlier merge renamed: its representative must have one definition */
               ok = false;
         } else if (o->kind != OPK_IMM)
            ok = false;
      }
      if (!ok || dst == ~0u || pinned(p->f, dst))
         continue;
      unsigned dcls = agx3_vreg_class(p->f, dst);
      unsigned lo = i > start + 400 ? i - 400 : start;
      for (unsigned j = lo; j < i; j++) {
         struct agx3_instr *e = &p->ins[j];
         if (p->dead[j] || e->id != u->id || !same_instr(e, u, rn))
            continue;
         unsigned ed = ~0u;
         for (unsigned q = 0; q < e->nops; q++)
            if (e->ops[q].kind == OPK_DST)
               ed = e->ops[q].v;
         if (ed == ~0u || p->ndef[ed] != 1 || pinned(p->f, ed) || agx3_vreg_class(p->f, ed) != dcls)      /* 17.1: one register class (an H16 and an R32 result are different registers) */
            continue;
         bool forbid = false;
         for (unsigned k = 0; k < nfb && !forbid; k++)
            forbid = (rn[fb[k][0]] == rn[dst] && rn[fb[k][1]] == rn[ed]) || (rn[fb[k][1]] == rn[dst] && rn[fb[k][0]] == rn[ed]);
         if (forbid)
            continue;
         rn[dst] = rn[ed];
         kill(p, i);
         ncse++;
         break;
      }
   }
   if (ncse) {
      for (unsigned i = 0; i < p->n; i++)
         if (!p->dead[i])
            for (unsigned q = 0; q < p->ins[i].nops; q++)
               if (p->ins[i].ops[q].kind == OPK_SRC)
                  p->ins[i].ops[q].v = rn[p->ins[i].ops[q].v];
   }
   p->ncse = ncse;
   free(fb);
   free(rn);
   if (ncse)
      recount(p);
}

static void imm_forms(struct pctx *p, unsigned allowed, unsigned allowed_unproven)
{
   for (unsigned i = 0; i < p->n; i++) {
      struct agx3_instr *s = &p->ins[i];
      if (p->dead[i])
         continue;
      struct agx3_instr n;
      memset(&n, 0, sizeof n);
      uint32_t k;
      bool unproven = false;
      if ((s->id == 15312 || s->id == 17166) && s->nops == 8 && plain_src(&s->ops[3]) && s->ops[5].kind == OPK_SRC && s->ops[7].imm == 0x20 &&
          is_const_def(p, s->ops[5].v, &k) && k < 32) {
         unproven = s->id == 17166 || (!agx3_opts.precedent_off && k != 24);      /* fix pass 1: op15311 has precedent with the amount 24 only (g3_i8_sx) */
         if (unproven ? !(allowed_unproven & PEEP_IMM) : !(allowed & PEEP_IMM))
            continue;
         n.id = s->id == 15312 ? 15311 : 17165;
         n.nops = 7;
         n.ops[0] = s->ops[0];
         n.ops[1] = OP_I(0);
         n.ops[2] = OP_I(0);
         n.ops[3] = s->ops[3];
         n.ops[4] = OP_I(0);
         n.ops[5] = OP_I(k);
         n.ops[6] = OP_I(0x20);
      } else if (s->id == 16959 && s->nops == 6 && plain_src(&s->ops[2]) && s->ops[4].kind == OPK_SRC && s->ops[4].half == 1 && is_const_def(p, s->ops[4].v, &k) && k < 32 &&
                 ((allowed & PEEP_IMM) && (agx3_opts.precedent_off || k == 24) ? true : (!agx3_opts.precedent_off && k != 24 && (allowed_unproven & PEEP_IMM)) ? (unproven = true) : false)) {
         n.id = 16957;
         n.nops = 5;
         n.ops[0] = s->ops[0];
         n.ops[1] = OP_I(0);
         n.ops[2] = s->ops[2];
         n.ops[3] = OP_I(0x8);
         n.ops[4] = OP_I(k);
      } else if (s->id == 12592 && s->nops == 6 && plain_src(&s->ops[2]) && plain_src(&s->ops[4]) && is_const_def(p, s->ops[4].v, &k) && k <= 255 &&
                 (allowed_unproven & PEEP_IMM)) {
         unproven = true;
         n.id = 12591;
         n.nops = 5;
         n.ops[0] = s->ops[0];
         n.ops[1] = OP_I(0);
         n.ops[2] = s->ops[2];
         n.ops[3] = OP_I(0);
         n.ops[4] = OP_I(k);
      } else
         continue;
      unsigned amt = (s->id == 16959 || s->id == 12592) ? s->ops[4].v : s->ops[5].v;
      set_base(&n);
      p->ins[i] = n;
      if (p->nuse[amt])
         p->nuse[amt]--;
      drop_const(p, amt);
      if (unproven)
         p->nimm_unproven++;
      else
         p->nimm++;
   }
}

/* section 15: the native path's immediate forms (Apple's own forms, every one byte-exact against gpudb rows: capg_rows_imm.tsv). A constant operand read from a single-definition ldimm
 * becomes the immediate of the instruction's immediate variant; the ldimm goes when nothing else reads it.
 *   integer (PEEP_IIMM): iadd 11082 -> 11079 (imm8 + Rb << n; the constant either source), isub 12592 -> 12591 (Ra - imm8) / 12589 (imm8 - Rb), and 443 -> 442, or 14496 -> 14495,
 *            xor 17880 -> 17879 (imm8, the constant either source); x + k with -255 <= k < 0 -> 12591 x - (-k)
 *   float (PEEP_FIMM): fadd 1020 -> 1028 (imm + Rb), fmul 3312 -> 3320 (imm * Rb), ffma 2212 -> 2214 (a * b + imm), 2220 (a * imm + c), 2222 (a * imm + imm); the immediate is the 8-bit float
 *            of the ALU (sign bit 7, exponent bits 4..6, mantissa bits 0..3: e = 0 -> m / 64, else (16 + m) * 2^(e - 7); 0.5 = 0x20, 1.0 = 0x30, 2.0 = 0x40, 0.25 = 0x10, -1.0 = 0xb0); only
 *            constants that the format holds exactly. A negate / abs modifier (#0x2 / #0x4) on the constant operand goes into the immediate. */
bool agx3_fp8_code(uint32_t bits, uint32_t *code)
{
   for (uint32_t c = 0; c < 256; c++) {
      unsigned e = (c >> 4) & 7, m = c & 15;
      uint32_t b;
      if (!e && !m)
         b = 0;
      else {
         /* (16 + m) * 2^(e - 7) for e > 0, m * 2^-6 for e = 0: normalise to 1.f * 2^x */
         unsigned mant = e ? 16 + m : m;
         int ex = e ? (int)e - 7 : -6;
         while (mant < 16)
            mant <<= 1, ex--;
         /* mant = 16..31 -> 1.(mant - 16) / 16 * 2^(ex + 4) */
         b = (uint32_t)(ex + 4 + 127) << 23 | (uint32_t)(mant - 16) << 19;
      }
      if (c & 0x80)
         b |= 0x80000000u;
      if (b == bits) {
         *code = c;
         return true;
      }
   }
   return false;
}

/* a constant source as the 8-bit float immediate (its modifier folded in) */
static bool fconst(struct pctx *p, const struct agx3_op *o, const struct agx3_op *mod, uint32_t *code)
{
   uint32_t k;
   if (!plain_src(o) || (mod->imm & ~(uint64_t)0x6) || !is_const_def(p, o->v, &k))
      return false;
   if (mod->imm & 0x4)
      k &= 0x7fffffffu;
   if (mod->imm & 0x2)
      k ^= 0x80000000u;
   return agx3_fp8_code(k, code);
}

static void use_const(struct pctx *p, unsigned v)
{
   if (p->nuse[v])
      p->nuse[v]--;
   drop_const(p, v);
}

/* DWM (D3D11-PATH D.7): `op926 Rd = sat(Rs)` with Rs defined once by an interpolation multiply op3248 an f32setexp op3320 or an fmul op3312 and read only here -> the producer's saturating
 * form writes Rd (op3184, op3128, op3120: Apple's forms for a blended source, oracle varysat / texk_alpha / texvc_alpha, capg_rows_dwm.tsv) */
static void fold_sat(struct pctx *p)
{
   for (unsigned i = 0; i < p->n; i++) {
      struct agx3_instr *u = &p->ins[i];
      if (p->dead[i] || u->id != 926 || u->nops != 5 || !plain_src(&u->ops[2]) || u->ops[3].imm || u->ops[0].half || u->ops[0].ntup)
         continue;
      unsigned s = u->ops[2].v, d = u->ops[0].v;
      if (s >= p->f->nvregs || d >= p->f->nvregs || p->ndef[s] != 1 || p->nuse[s] != 1 || p->ndef[d] != 1 || pinned(p->f, s) || pinned(p->f, d))
         continue;
      struct agx3_instr *j = &p->ins[p->defi[s]];
      if (p->dead[p->defi[s]] || (j->id != 3248 && j->id != 3320 && j->id != 3312) || j->ops[0].half || j->ops[0].off || j->ops[0].ntup || p->defi[s] > i)
         continue;
      if (agx3_vreg_class(p->f, s) != agx3_vreg_class(p->f, d))
         continue;
      j->id = j->id == 3248 ? 3184 : j->id == 3320 ? 3128 : 3120;
      j->ops[0].v = d;
      p->ndef[s] = 0;
      p->nuse[s] = 0;
      p->defi[d] = p->defi[s];
      p->dead[i] = true;
      p->nfimm++;
   }
}

static void fimm_forms(struct pctx *p)
{
   for (unsigned i = 0; i < p->n; i++) {
      struct agx3_instr *s = &p->ins[i];
      if (p->dead[i] || s->ops[0].kind != OPK_DST)
         continue;
      struct agx3_instr n;
      memset(&n, 0, sizeof n);
      uint32_t ca, cb, cc;
      unsigned drop[2] = {~0u, ~0u};
      if ((s->id == 1020 || s->id == 3312) && s->nops == 6) {
         unsigned q;
         if (fconst(p, &s->ops[4], &s->ops[5], &cb))
            q = 2, drop[0] = s->ops[4].v;
         else if (fconst(p, &s->ops[2], &s->ops[3], &cb))
            q = 4, drop[0] = s->ops[2].v;
         else
            continue;
         n.id = s->id == 1020 ? 1028 : 3320;
         n.nops = 5;
         n.ops[0] = s->ops[0];
         n.ops[1] = OP_I(s->ops[1].imm);
         n.ops[2] = OP_I(cb);
         n.ops[3] = s->ops[q];
         n.ops[4] = s->ops[q + 1];
      } else if (s->id == 2212 && s->nops == 8) {
         struct agx3_op a = s->ops[2], ma = s->ops[3], b = s->ops[4], mb = s->ops[5];
         bool kb = fconst(p, &b, &mb, &cb), ka = !kb && fconst(p, &a, &ma, &ca);
         if (ka) {                              /* a * b is commutative: the constant goes to the b position */
            struct agx3_op t = a, mt = ma;
            a = b, ma = mb, b = t, mb = mt;
            cb = ca, kb = true;
         }
         bool kc = fconst(p, &s->ops[6], &s->ops[7], &cc);
         n.ops[0] = s->ops[0];
         n.ops[1] = OP_I(s->ops[1].imm);
         n.ops[2] = a;
         n.ops[3] = ma;
         if (kb && kc) {
            n.id = 2222, n.nops = 6;
            n.ops[4] = OP_I(cb);
            n.ops[5] = OP_I(cc);
            drop[0] = b.v, drop[1] = s->ops[6].v;
         } else if (kb) {
            n.id = 2220, n.nops = 7;
            n.ops[4] = OP_I(cb);
            n.ops[5] = s->ops[6];
            n.ops[6] = s->ops[7];
            drop[0] = b.v;
         } else if (kc) {
            n.id = 2214, n.nops = 7;
            n.ops[4] = b;
            n.ops[5] = mb;
            n.ops[6] = OP_I(cc);
            drop[0] = s->ops[6].v;
         } else
            continue;
      } else
         continue;
      if (agx3_opinfo(n.id))
         set_base(&n);
      p->ins[i] = n;
      for (unsigned k = 0; k < 2; k++)
         if (drop[k] != ~0u)
            use_const(p, drop[k]);
      p->nfimm++;
   }
}

static void iimm_forms(struct pctx *p)
{
   for (unsigned i = 0; i < p->n; i++) {
      struct agx3_instr *s = &p->ins[i];
      if (p->dead[i] || s->ops[0].kind != OPK_DST || s->nops != 6)
         continue;
      if (s->id != 11082 && s->id != 12592 && s->id != 443 && s->id != 14496 && s->id != 17880)
         continue;
      uint32_t ka = 0, kb = 0;
      bool ca = plain_src(&s->ops[2]) && is_const_def(p, s->ops[2].v, &ka), cb = plain_src(&s->ops[4]) && is_const_def(p, s->ops[4].v, &kb);
      if (ca == cb)
         continue;
      struct agx3_instr n;
      memset(&n, 0, sizeof n);
      unsigned kv = cb ? s->ops[4].v : s->ops[2].v, rq = cb ? 2 : 4;
      uint32_t k = cb ? kb : ka;
      uint64_t mk = s->ops[cb ? 5 : 3].imm;       /* the constant's modifier: plain only (an integer modifier changes the value) */
      if (mk)
         continue;
      n.ops[0] = s->ops[0];
      n.ops[1] = OP_I(s->ops[1].imm);
      if (s->id == 11082) {
         unsigned sh = (unsigned)(s->ops[5].imm >> 8) & 0xf;
         if (cb && sh)
            continue;                              /* the constant is the shifted source: not folded */
         if (k <= 0xff) {
            n.id = 11079, n.nops = 5;
            n.ops[2] = OP_I(k);
            n.ops[3] = s->ops[rq];
            n.ops[4] = s->ops[rq + 1];
         } else if (k >= 0xffffff01u && !((s->ops[rq + 1].imm >> 8) & 0xf)) {
            n.id = 12591, n.nops = 5;
            n.ops[2] = s->ops[rq];
            n.ops[3] = s->ops[rq + 1];
            n.ops[4] = OP_I((uint32_t)-k);
         } else
            continue;
      } else if (s->id == 12592) {
         if (k > 0xff)
            continue;
         if (cb) {
            n.id = 12591, n.nops = 5;
            n.ops[2] = s->ops[2];
            n.ops[3] = s->ops[3];
            n.ops[4] = OP_I(k);
         } else {
            n.id = 12589, n.nops = 5;
            n.ops[2] = OP_I(k);
            n.ops[3] = s->ops[4];
            n.ops[4] = s->ops[5];
         }
      } else {
         if (k > 0xff)
            continue;
         n.id = s->id == 443 ? 442 : s->id == 14496 ? 14495 : 17879;
         n.nops = 5;
         n.ops[2] = s->ops[rq];
         n.ops[3] = s->ops[rq + 1];
         n.ops[4] = OP_I(k);
      }
      set_base(&n);
      p->ins[i] = n;
      use_const(p, kv);
      p->niimm++;
   }
}

static bool pinned(const struct agx3_func *f, unsigned v)
{
   for (unsigned k = 0; k < f->npins; k++)
      if (f->pins[k].v == v)
         return true;
   return false;
}

/* section 15 (PEEP_COPY): `op11079 Rd, #f, #0, Rs, #0` (a plain move) with Rd and Rs single-definition values of the same class, Rs a whole register or a component of a tuple (the copy out of a
 * vector load), and every read of Rd a plain whole-register source of a real instruction: the readers read Rs (Apple reads the load result directly). Pinned values stay (their copy moves a
 * value into a fixed register). */
static void copy_prop(struct pctx *p)
{
   unsigned nv = p->f->nvregs;
   for (unsigned i = 0; i < p->n; i++) {
      struct agx3_instr *c = &p->ins[i];
      if (p->dead[i] || c->id != 11079 || c->nops != 5 || c->ops[1].imm || c->ops[2].kind != OPK_IMM || c->ops[2].imm || c->ops[4].imm || c->ops[0].kind != OPK_DST || c->ops[3].kind != OPK_SRC)
         continue;
      const struct agx3_op *d = &c->ops[0], *s = &c->ops[3];
      if (d->half || d->off || d->ntup || s->half || s->ntup || d->v >= nv || s->v >= nv || p->ndef[d->v] != 1 || p->ndef[s->v] != 1 || pinned(p->f, d->v) || pinned(p->f, s->v))
         continue;
      unsigned cd = agx3_vreg_class(p->f, d->v), cs = agx3_vreg_class(p->f, s->v);
      if (cd != RC_R32 || !(cs == RC_R32 || ((cs == RC_PAIR || cs == RC_QUAD) && s->off < agx3_rclass_size(cs) / 2)))
         continue;
      unsigned dv = d->v, nfound = 0;
      bool ok = true;
      for (unsigned j = i + 1; j < p->n && ok; j++) {
         struct agx3_instr *u = &p->ins[j];
         if (p->dead[j])
            continue;
         for (unsigned q = 0; q < u->nops; q++)
            if (u->ops[q].kind == OPK_SRC && u->ops[q].v == dv) {
               if (!plain_src(&u->ops[q]) || agx3_is_pseudo(u->id) || is_cf(u))
                  ok = false;
               nfound++;
            }
      }
      if (!ok || nfound != p->nuse[dv] || !nfound)
         continue;
      struct agx3_op src = *s;
      for (unsigned j = i + 1; j < p->n; j++) {
         struct agx3_instr *u = &p->ins[j];
         if (p->dead[j])
            continue;
         for (unsigned q = 0; q < u->nops; q++)
            if (u->ops[q].kind == OPK_SRC && u->ops[q].v == dv) {
               u->ops[q].v = src.v;
               u->ops[q].off = src.off;
            }
      }
      p->nuse[s->v] += nfound;
      p->nuse[dv] = 0;
      kill(p, i);
      p->ncopy++;
   }
}

/* 17.1: the instruction writes exactly one register (operand 0) and nothing else: no second register destination, no uniform window ('W'), no flag ('f'). Every pure id has that
 * pattern today; the check keeps DCE from dropping an instruction whose other result is read if one is added */
static bool single_result(const struct agx3_instr *u)
{
   const struct agx3_opinfo *oi = agx3_opinfo(u->id);
   if (!oi || oi->pattern[0] != 'd' || u->ops[0].kind != OPK_DST)
      return false;
   for (unsigned q = 1; q < u->nops && oi->pattern[q]; q++)
      if (oi->pattern[q] == 'd' || oi->pattern[q] == 'W' || oi->pattern[q] == 'f' || u->ops[q].kind == OPK_DST)
         return false;
   return true;
}

/* section 15 (PEEP_DCE): pure instructions whose single whole-register result nothing reads, to a fixed point (the leftovers of the folds above and of the instruction selection) */
static void dce(struct pctx *p)
{
   bool again = true;
   while (again) {
      again = false;
      for (unsigned i = p->n; i-- > 0;) {
         struct agx3_instr *u = &p->ins[i];
         if (p->dead[i] || !pure_id(u->id) || !single_result(u))
            continue;
         const struct agx3_op *d = &u->ops[0];
         if (d->half || d->off || d->ntup || d->v >= p->f->nvregs || p->ndef[d->v] != 1 || p->nuse[d->v] || pinned(p->f, d->v))
            continue;
         kill(p, i);
         p->ndce++;
         again = true;
      }
   }
}

/* fneg / fabs into the source modifiers of fadd / fmul / ffma (no precedent beyond fadd source 2: unproven switch only) */
static void fold_modifiers(struct pctx *p)
{
   for (unsigned i = 0; i < p->n; i++) {
      struct agx3_instr *u = &p->ins[i];
      if (p->dead[i] || !(u->id == 1020 || u->id == 3312 || u->id == 2212))
         continue;
      unsigned nsrc = u->id == 2212 ? 3 : 2;
      for (unsigned q = 0; q < nsrc; q++) {
         struct agx3_op *so = &u->ops[2 + 2 * q];
         struct agx3_op *mo = &u->ops[3 + 2 * q];
         if (!plain_src(so) || (mo->imm & 0x6) || so->v >= p->f->nvregs || p->ndef[so->v] != 1 || p->nuse[so->v] != 1)
            continue;
         unsigned j = p->defi[so->v];
         struct agx3_instr *d = &p->ins[j];
         uint32_t k;
         if (p->dead[j] || j >= i || d->nops != 6 || !plain_src(&d->ops[2]) || !plain_src(&d->ops[4]) || d->ops[3].imm || d->ops[5].imm || !is_const_def(p, d->ops[4].v, &k))
            continue;
         uint64_t bit;
         if (d->id == 17880 && k == 0x80000000u)
            bit = 0x2;
         else if (d->id == 443 && k == 0x7fffffffu)
            bit = 0x4;
         else
            continue;
         unsigned x = d->ops[2].v, kv = d->ops[4].v;
         if (!stable_between(p, j, i, x))
            continue;
         so->v = x;
         mo->imm |= bit;
         p->nuse[so->v]++;
         kill(p, j);
         drop_const(p, kv);
         p->nmod++;
      }
   }
}

/* skip jumps: `op482 #0x0, @L` right after the push of a nest 1 if scope and the label L right in front of its pop: when no lane enters the arm the arm is skipped (cf_jnone_fwd, hardware PASS).
 * Perf only: ONE MORE instruction per scope, so it is not part of `all`; arms shorter than 4 instructions are left alone. */
static void insert_skips(struct pctx *p)
{
   struct agx3_instr *ins = p->ins;
   unsigned n = p->n, maxlab = 0;
   for (unsigned i = 0; i < n; i++)
      if (ins[i].id == AGX3_ID_LABEL && ins[i].ops[0].v + 1 > maxlab)
         maxlab = ins[i].ops[0].v + 1;
   unsigned *pop_of = calloc(n + 1, sizeof(unsigned));
   unsigned depth = 0, stk[64];
   for (unsigned i = 0; i < n; i++) {
      if (ins[i].id == 602 || ins[i].id == 603) {
         if (depth < 64)
            stk[depth] = i;
         depth++;
      } else if (ins[i].id == 597 && depth) {
         depth--;
         if (depth < 64)
            pop_of[stk[depth]] = i;
      }
   }
   unsigned cap = n + 2 * n / 4 + 8, m = 0;
   struct agx3_instr *out = malloc(cap * sizeof(*out));
   unsigned *lab_at = calloc(n + 1, sizeof(unsigned));      /* pop index -> label + 1 */
   unsigned nsk = 0;
   for (unsigned i = 0; i < n; i++) {
      /* the else arm of an if / else pair (its compare is the complement of the then arm's on the same register, right after the then arm's pop) gets no jump of its own:
       * both jumps taken is impossible (the lanes that skip the then arm are the else arm's), but a path-insensitive last-use check would see it */
      bool else_arm = false;
      if ((ins[i].id == 602 || ins[i].id == 603) && i >= 2 && ins[i - 2].id == 597 && ins[i - 1].id == 11169) {
         for (unsigned j = 1; j + 2 < i; j++)
            if ((ins[j].id == 602 || ins[j].id == 603) && pop_of[j] == i - 2 && ins[j - 1].id == 11169 && plain_src(&ins[j - 1].ops[3]) && plain_src(&ins[i - 1].ops[3]) &&
                ins[j - 1].ops[3].v == ins[i - 1].ops[3].v && ((ins[j - 1].ops[2].imm == 0xa && ins[i - 1].ops[2].imm == 0xc) || (ins[j - 1].ops[2].imm == 0xc && ins[i - 1].ops[2].imm == 0xa)))
               else_arm = true;
      }
      if (!else_arm && (ins[i].id == 602 || ins[i].id == 603) && ins[i].ops[1].v != AGX3_FLAGTRUE && ins[i].ops[2].imm == 1 && pop_of[i] && pop_of[i] - i >= 5) {
         bool cf_inside = false;
         for (unsigned j = i + 1; j < pop_of[i]; j++)
            cf_inside |= agx3_is_cf_id(ins[j].id) || ins[j].id == AGX3_ID_LABEL || ins[j].id == 11169 || ins[j].id == 11170;
         if (!cf_inside) {
            unsigned lab = maxlab++;
            lab_at[pop_of[i]] = lab + 1;
            out[m++] = ins[i];
            struct agx3_instr j;
            memset(&j, 0, sizeof j);
            j.id = 482;
            j.nops = 2;
            j.ops[0] = OP_I(0);
            j.ops[1] = OP_L(lab);
            out[m++] = j;
            nsk++;
            continue;
         }
      }
      if (ins[i].id == 597 && lab_at[i]) {
         struct agx3_instr l;
         memset(&l, 0, sizeof l);
         l.id = AGX3_ID_LABEL;
         l.nops = 1;
         l.ops[0] = OP_L(lab_at[i] - 1);
         out[m++] = l;
      }
      out[m++] = ins[i];
   }
   free(p->f->blocks[0].ins);
   p->f->blocks[0].ins = out;
   p->f->blocks[0].n = m;
   p->f->blocks[0].cap = cap;
   p->ins = out;
   p->n = m;
   p->nskip = nsk;
   free(pop_of);
   free(lab_at);
}

static void compact(struct pctx *p)
{
   unsigned m = 0;
   for (unsigned i = 0; i < p->n; i++)
      if (!p->dead[i])
         p->ins[m++] = p->ins[i];
   p->f->blocks[0].n = m;
   p->n = m;
}

void agx3_peephole(struct agx3_func *f)
{
   if (!agx3_opts.peep && !agx3_opts.peep_unproven)
      return;
   struct pctx p = {0};
   p.f = f;
   p.ins = f->blocks[0].ins;
   p.n = f->blocks[0].n;
   p.ndef = calloc(f->nvregs + 1, sizeof(unsigned));
   p.nuse = calloc(f->nvregs + 1, sizeof(unsigned));
   p.defi = calloc(f->nvregs + 1, sizeof(unsigned));
   p.dead = calloc(p.n + 1, 1);
   for (unsigned i = 0; i < p.n; i++)
      agx3_foreach_reg(&p.ins[i], cb_count, &p);
   if (agx3_opts.peep & PEEP_CSE)
      cse_regions(&p);
   if (agx3_opts.peep & PEEP_CMP) {
      fuse_compares(&p);
      elide_ne_zero(&p);
   }
   if ((agx3_opts.peep | agx3_opts.peep_unproven) & PEEP_IMM)
      imm_forms(&p, agx3_opts.peep, agx3_opts.peep_unproven);
   if (agx3_opts.peep_unproven & PEEP_MOD)
      fold_modifiers(&p);
   if (agx3_opts.peep & PEEP_IIMM)
      iimm_forms(&p);
   if (agx3_opts.peep & PEEP_FIMM)
      fimm_forms(&p);
   if (agx3_opts.peep & PEEP_FIMM)
      fold_sat(&p);
   if (agx3_opts.peep & PEEP_COPY)
      copy_prop(&p);
   if (agx3_opts.peep & PEEP_DCE)
      dce(&p);
   compact(&p);
   if (agx3_opts.peep & PEEP_SKIP)
      insert_skips(&p);
   f->peep_skips = p.nskip;
   f->peep_fused = p.nfused;
   f->peep_imm = p.nimm;
   f->peep_cse = p.ncse;
   f->peep_fimm = p.nfimm + p.niimm;
   f->peep_copy = p.ncopy + p.ndce;
   f->peep_unproven = p.nimm_unproven + p.nmod;
   free(p.ndef);
   free(p.nuse);
   free(p.defi);
   free(p.dead);
}
