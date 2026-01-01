// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The passes of the Python stage drivers (frag/compile.py legalize, frag/vertex.py short_copies / add_waits) on the typed program. */
#include "agx3c_native.h"
#include <stdio.h>

static const char *pat_of(const struct agx3_instr *i)
{
   const struct agx3_opinfo *oi = agx3_opinfo(i->id);
   if (!oi || !oi->pattern || strlen(oi->pattern) != i->nops) return NULL;
   return oi->pattern;
}

static bool is_reg(const struct agx3_op *o) { return o->kind == OPK_SRC || o->kind == OPK_DST; }

static bool has_label(const struct agx3_instr *i)
{
   if (i->id == AGX3_ID_LABEL) return true;
   for (unsigned k = 0; k < i->nops; k++)
      if (i->ops[k].kind == OPK_LABEL) return true;
   return false;
}

/* frag/compile.py legalize: "The black box encodes a form only for the flags / modifier words it knows ... a line the tool refuses gets the nearest word it accepts, tried in the order
 * original, #0x0, #0x20, #0x10 per source modifier and, for the destination flags word, with and without 0x20". Here "refuses" = the C encoder returns 0. */
unsigned agx3c_legalize(struct agx3c_prog *p, char *err, size_t errsz, bool *ok)
{
   unsigned changes = 0;
   uint8_t buf[32];
   *ok = true;
   for (unsigned k = 0; k < p->n; k++) {
      struct agx3_instr *i = &p->ins[k];
      if (has_label(i) || agx3c_encode_instr(i, 0, buf)) continue;
      const char *pat = pat_of(i);
      if (!pat) { snprintf(err, errsz, "the encoder refuses instruction %u (op%u) and its operand shape is unknown here", k, i->id); *ok = false; return changes; }
      unsigned slot_p[16], nslot = 0, nmod = 0;
      uint64_t cand[16][4];
      unsigned ncand[16];
      for (unsigned q = 1; q < i->nops; q++)
         if (pat[q - 1] == 's' && pat[q] == '#' && is_reg(&i->ops[q - 1]) && nslot < 16) {
            uint64_t o = i->ops[q].imm;
            unsigned c = 0;
            cand[nslot][c++] = o;
            static const uint64_t alt[3] = {0x0, 0x20, 0x10};
            for (unsigned a = 0; a < 3; a++) if (alt[a] != o) cand[nslot][c++] = alt[a];
            ncand[nslot] = c; slot_p[nslot++] = q; nmod++;
         }
      for (unsigned q = 1; q < i->nops; q++)
         if ((pat[q - 1] == 'd' || pat[q - 1] == 'S') && pat[q] == '#' && nslot < 16) {
            uint64_t o = i->ops[q].imm;
            unsigned c = 0;
            cand[nslot][c++] = o;
            if (pat[q - 1] == 'd') cand[nslot][c++] = o ^ 0x20;
            ncand[nslot] = c; slot_p[nslot++] = q;
         }
      (void)nmod;
      /* combos in the order of itertools.product, tried by increasing number of changed slots (stable) */
      bool found = false;
      for (unsigned nch = 0; nch <= nslot && !found; nch++) {
         unsigned idx[16] = {0};
         for (;;) {
            unsigned ch = 0;
            for (unsigned s = 0; s < nslot; s++) ch += idx[s] != 0;
            if (ch == nch) {
               struct agx3_instr t = *i;
               for (unsigned s = 0; s < nslot; s++) t.ops[slot_p[s]].imm = cand[s][idx[s]];
               if (agx3c_encode_instr(&t, 0, buf)) { *i = t; found = true; break; }
            }
            int s = (int)nslot - 1;
            while (s >= 0 && ++idx[s] == ncand[s]) idx[s--] = 0;
            if (s < 0) break;
         }
      }
      if (!found) {
         snprintf(err, errsz, "the encoder refuses instruction %u (op%u) with every hint word tried", k, i->id);
         if (getenv("AGX3C_DEBUG")) {
            fprintf(stderr, "refused op%u:", i->id);
            for (unsigned q = 0; q < i->nops; q++) fprintf(stderr, " [k%d v%u r%u imm%#llx h%u t%u]", (int)i->ops[q].kind, i->ops[q].v, i->ops[q].reg, (unsigned long long)i->ops[q].imm, i->ops[q].half, i->ops[q].ntup);
            fprintf(stderr, "\n");
         }
         *ok = false;
         return changes;
      }
      changes++;
   }
   return changes;
}

/* frag/vertex.py short_copies: the register move `op11079 Rd, #flags, #0, Rs, #m` (flags only wait bits) becomes the 4-byte `op606 Rd, #(0x20|flags), Rs, #m` */
unsigned agx3c_short_copies(struct agx3c_prog *p)
{
   unsigned n = 0;
   for (unsigned k = 0; k < p->n; k++) {
      struct agx3_instr *i = &p->ins[k];
      if (i->id == 11079 && i->nops == 5 && is_reg(&i->ops[0]) && is_reg(&i->ops[3]) && i->ops[2].kind == OPK_IMM && i->ops[2].imm == 0 && i->ops[1].kind == OPK_IMM &&
          !(i->ops[1].imm & ~0xff000000ull)) {
         struct agx3_instr t;
         memset(&t, 0, sizeof t);
         t.id = 606; t.nops = 4;
         t.ops[0] = i->ops[0];
         t.ops[1] = i->ops[1]; t.ops[1].imm |= 0x20;
         t.ops[2] = i->ops[3];
         t.ops[3] = i->ops[4];
         *i = t;
         n++;
      }
   }
   return n;
}

static void regset(uint32_t *s, const struct agx3_op *o)
{
   if (!is_reg(o)) return;
   unsigned c = o->ntup > 1 ? o->ntup : 1;
   for (unsigned q = 0; q < c; q++)
      if (o->v + q < 128) s[(o->v + q) / 32] |= 1u << ((o->v + q) % 32);
}

/* frag/vertex.py add_waits */
unsigned agx3c_add_waits(struct agx3c_prog *p, const struct agx3c_pending *pend_in, unsigned npend, bool *ok)
{
   struct agx3c_pending pend[16];
   unsigned np = npend, added = 0;
   *ok = true;
   if (npend > 16) { *ok = false; return 0; }
   memcpy(pend, pend_in, npend * sizeof pend[0]);
   for (unsigned k = 0; k < p->n; k++) {
      struct agx3_instr *i = &p->ins[k];
      const char *pat = pat_of(i);
      if (!pat) { *ok = false; return added; }
      uint32_t reads[4] = {0, 0, 0, 0};
      for (unsigned q = 0; q < i->nops; q++)
         if (pat[q] == 's' || pat[q] == 'S' || pat[q] == 'd' || (pat[q] == 'B' && is_reg(&i->ops[q]))) regset(reads, &i->ops[q]);   /* 'B' holding a register: the op606 of short_copies (pattern d#B#, R <- R) reads it (INTEGRATION 013) */
      uint64_t waits = 0;
      for (unsigned e = 0; e < np; e++)
         if ((pend[e].regs[0] & reads[0]) | (pend[e].regs[1] & reads[1]) | (pend[e].regs[2] & reads[2]) | (pend[e].regs[3] & reads[3])) waits |= 1ull << (23 + pend[e].tok);
      if (!waits) continue;
      unsigned fi = (pat[0] == 'd' || pat[0] == 'S' || pat[0] == 'f') ? 1 : 0;
      i->ops[fi].imm |= waits;
      for (unsigned tk = 1; tk < 9; tk++)
         if (waits >> (23 + tk) & 1) {
            unsigned m = 0;
            for (unsigned e = 0; e < np; e++) if (pend[e].tok != tk) pend[m++] = pend[e];
            np = m;
            added++;
         }
   }
   return added;
}
