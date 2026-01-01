// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S2: control-flow structure of the instruction stream (design D3 / 4.2).
 *
 * The isel emits one linear stream. This file derives from it, and ONLY from the stream (so the
 * passes and the validators see exactly what the listing says):
 *   - the basic blocks (split before and after every pop, after every other control-flow id, at labels),
 *   - the edges. The graph is deliberately a superset of what the lane masks do, because the
 *     Python lint and the last-use rule must be sound without modelling masks:
 *       push of an `if` scope:  next block, and the block after the matching pop (no lane active)
 *       push of a loop scope:   next block
 *       break (598/599):        next block, and the loop's pop (the lanes that left wait there)
 *       back edge (478):        the label (the instruction after the loop push), and the next block
 *       everything else:        the next block
 *     Sibling scopes (the else arm after the then arm) are plain fall-through, so a value that the
 *     else arm reads is live through the then arm.
 *   - agx3_validate_cf: the nest discipline, the flag discipline and the hardware-precedent rules.
 *
 * Hardware precedent (ktab kernels + passed replays; the same table is rebuilt independently by
 * tests/test_s2_shapes.py from the decoded kernels):
 *   if scope       nest 1, 2, 3 (cf_if_st, cf_nest2, cf_nest3), push id 602; id 603 only at nest 1 (cf_ifnot)
 *   two ifs in a row at nest 1 (cf_ifelse, g3_tg_add)
 *   loop           nest 1 (cf_loop_dw, cf_loop_brk3), nest 2 directly inside an if scope of nest 1 (cf_loop_if, rp2t_loop_guard)
 *   breaks         598 / 599 at the loop's own nest (1 or 2), several per loop (cf_loop_brk, cf_loop_brk3)
 *   back edge      478 directly before the loop's pop, target = the instruction after the push (cf_loop_dw)
 * Without precedent (refused unless agx3_opts.allow_unproven): an if scope inside a loop scope
 * (E4), a loop inside a loop or inside an if of nest >= 2 (E6), nest > 3 (E6), an `else` at nest
 * >= 2 (E6), 482 / 595 / continue (E5).
 */
#include <stdlib.h>
#include <string.h>
#include "agx3_ir.h"

AGX3_TLS struct agx3_options agx3_opts = {.st_ld_gap = AGX3_ST_LD_GAP_DEFAULT};

/* MSCOLOR5: the flag writers: op11169 / op11170 and Apple's 16-bit compare op11172 (the group wrapper's "another colour group follows") */
static bool is_flag_wr(unsigned id) { return id == 11169 || id == 11170 || id == 11172; }

bool agx3_func_has_cf(const struct agx3_func *f)
{
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++)
         if (agx3_is_cf_id(f->blocks[b].ins[k].id) || is_flag_wr(f->blocks[b].ins[k].id))
            return true;
   return false;
}

static bool leader_before(const struct agx3_instr *i) { return i->id == 597 || i->id == AGX3_ID_LABEL; }
static bool ends_block(const struct agx3_instr *i) { return agx3_is_cf_id(i->id); }

struct scope {
   unsigned push, nest;
   bool loop, wrap;      /* wrap: an op603 #1 followed by its op482 skip (MSCOLOR5, Apple's per-colour-group wrapper): a pop of #n closes several of them */
};

bool agx3_cf_build(struct agx3_func *f, char *err, size_t errsz)
{
   if (f->nblocks != 1) {
      snprintf(err, errsz, "internal: agx3_cf_build expects the linear stream in one block");
      return false;
   }
   struct agx3_instr *L = f->blocks[0].ins;
   unsigned n = f->blocks[0].n;
   unsigned *match = malloc((n + 1) * sizeof(unsigned));  /* push -> pop, break -> pop of its loop, 478 -> label */
   unsigned *blk = malloc((n + 1) * sizeof(unsigned));
   bool *lead = calloc(n + 1, 1);
   struct scope st[64];
   unsigned sp = 0;
   bool ok = true;
   unsigned *else_of = malloc((n + 1) * sizeof(unsigned));   /* push -> its op595 (oracle e1 else form) */
   for (unsigned k = 0; k < n; k++)
      match[k] = else_of[k] = ~0u;
   for (unsigned k = 0; k < n && ok; k++) {
      unsigned id = L[k].id;
      if (id == 602 || id == 603) {
         if (sp >= 64) {
            snprintf(err, errsz, "malformed control flow: more than 64 open scopes");
            ok = false;
            break;
         }
         st[sp++] = (struct scope){k, (unsigned)L[k].ops[2].imm, L[k].ops[1].v == AGX3_FLAGTRUE, id == 603 && L[k].ops[2].imm == 1 && k + 1 < n && L[k + 1].id == 482};
      } else if (id == 597) {
         if (sp && st[sp - 1].nest == L[k].ops[1].imm) {
            match[st[sp - 1].push] = k;
            sp--;
         } else {
            /* MSCOLOR5: a pop of #n closes the innermost wrapper scopes whose amounts add up to n (Apple: three `op597 #2` and one `#1` close seven #1 scopes) */
            unsigned acc = 0, q = sp;
            while (q > 0 && st[q - 1].wrap && acc < L[k].ops[1].imm)
               acc += st[--q].nest;
            if (acc != L[k].ops[1].imm || !acc) {
               snprintf(err, errsz, "malformed control flow: instruction %u: pop #%llu does not close the innermost scope", k,
                        (unsigned long long)L[k].ops[1].imm);
               ok = false;
               break;
            }
            for (unsigned z = q; z < sp; z++)
               match[st[z].push] = k;
            sp = q;
         }
      } else if (id == 595) {
         if (sp)
            else_of[st[sp - 1].push] = k;
      } else if (id == 598 || id == 599 || id == 593 || id == 478 || id == 482) {
         /* the loop scope: innermost scope of the instruction's nest (a break) / innermost loop (a jump) */
         int q = (int)sp - 1;
         while (q >= 0 && !st[q].loop)
            q--;
         if (q < 0 && id == 482)             /* S7: a skip jump (op482 right after an if push, to the label in front of its pop) needs no loop */
            q = 0;
         if (q < 0) {
            snprintf(err, errsz, "malformed control flow: instruction %u (op%u) outside a loop scope", k, id);
            ok = false;
            break;
         }
         if (id == 598 || id == 599 || id == 593) {
            match[k] = st[q].push;                    /* resolved to the pop below */
         } else {
            unsigned lab = L[k].ops[1].v, t = ~0u;
            for (unsigned j = 0; j < n; j++)
               if (L[j].id == AGX3_ID_LABEL && L[j].ops[0].v == lab)
                  t = j;
            if (t == ~0u) {
               snprintf(err, errsz, "malformed control flow: instruction %u: label L%u is not defined", k, lab);
               ok = false;
               break;
            }
            match[k] = t;
         }
      }
   }
   if (ok && sp) {
      snprintf(err, errsz, "malformed control flow: %u scope(s) are never popped", sp);
      ok = false;
   }
   if (!ok) {
      free(match);
      free(else_of);
      free(blk);
      free(lead);
      return false;
   }
   for (unsigned k = 0; k < n; k++)
      if (L[k].id == 598 || L[k].id == 599 || L[k].id == 593)
         match[k] = match[match[k]];                  /* push index -> its pop */
   /* leaders */
   lead[0] = true;
   for (unsigned k = 0; k < n; k++) {
      if (leader_before(&L[k]))
         lead[k] = true;
      if (ends_block(&L[k]) && k + 1 < n)
         lead[k + 1] = true;
   }
   unsigned nb = 0;
   for (unsigned k = 0; k < n; k++) {
      if (lead[k])
         nb++;
      blk[k] = nb - 1;
   }
   if (!n)
      nb = 1;
   struct agx3_block *B = calloc(nb, sizeof(*B));
   for (unsigned k = 0; k < n; k++) {
      struct agx3_block *b = &B[blk[k]];
      if (b->n == b->cap) {
         b->cap = b->cap ? 2 * b->cap : 8;
         b->ins = realloc(b->ins, b->cap * sizeof(*b->ins));
      }
      b->ins[b->n++] = L[k];
   }
   /* edges from each block's last instruction */
   unsigned first = 0;
   int *skipdst = malloc((nb + 1) * sizeof(int));          /* S7: the skip edge of each if push (where op482 right after it lands in the model) */
   for (unsigned b = 0; b <= nb; b++)
      skipdst[b] = -1;
   for (unsigned b = 0; b < nb; b++) {
      unsigned last = first + B[b].n - 1;
      const struct agx3_instr *i = &L[last];
      unsigned id = i->id;
      int next = b + 1 < nb ? (int)b + 1 : -1;
      int s[2] = {-1, -1};
      if (id == 706) {
         /* no successor */
      } else if (id == 602 || id == 603) {
         s[0] = next;
         if (i->ops[1].v != AGX3_FLAGTRUE && else_of[last] != ~0u && blk[else_of[last]] + 1 < nb)
            s[1] = blk[else_of[last]] + 1;          /* the lanes that fail the push are the lanes of the op595 else arm */
         else if (i->ops[1].v != AGX3_FLAGTRUE && match[last] != ~0u && blk[match[last]] + 1 < nb) {
            s[1] = blk[match[last]] + 1;
            /* S4: the then / else pair of one `if`. The lanes that skip the then scope are exactly the lanes of the else scope
             * (its flag is the complement of the same condition register), so the skip edge goes straight to the else arm instead
             * of through the else's own skip edge: otherwise a value that both arms define (a phi) would look live from the
             * kernel entry, which costs registers and hides real use-before-def errors. */
            const struct agx3_block *eb = &B[s[1]];
            if (eb->n == 2 && eb->ins[0].id == 11169 && eb->ins[1].id == 602 && eb->ins[1].ops[1].v != AGX3_FLAGTRUE &&
                eb->ins[1].ops[2].imm == i->ops[2].imm && last > 0 && L[last - 1].id == 11169 && L[last - 1].ops[3].kind == OPK_SRC &&
                eb->ins[0].ops[3].kind == OPK_SRC && eb->ins[0].ops[3].v == L[last - 1].ops[3].v &&
                ((L[last - 1].ops[2].imm == 0xa && eb->ins[0].ops[2].imm == 0xc) || (L[last - 1].ops[2].imm == 0xc && eb->ins[0].ops[2].imm == 0xa)) &&
                s[1] + 1 < (int)nb) {
               s[1] = s[1] + 1;
               if (B[s[1]].n == 1 && B[s[1]].ins[0].id == 482 && s[1] + 1 < (int)nb)      /* S7: the else arm's own skip jump (not taken: every lane that skipped the then arm is in the else arm) */
                  s[1] = s[1] + 1;
            }
         }
      } else if (id == 598 || id == 599 || id == 593) {
         s[0] = next;
         s[1] = blk[match[last]];
      } else if (id == 482) {
         /* S7 skip jump: it is taken exactly when no lane entered the scope, i.e. where the push's own skip edge goes (an if / else pair: straight into the else arm, see above); the label in front
          * of the pop is only reached by the end of the arm. Landing on the label in the model would let the else's own skip edge look reachable and make values of the phi pair undefined. */
         s[0] = b > 0 ? skipdst[b - 1] : -1;
         s[1] = next;
         if (s[0] < 0)
            s[0] = blk[match[last]];
      } else if (id == 478) {
         s[0] = blk[match[last]];
         s[1] = next;
      } else if (id == 595 && agx3_opts.nest_apple) {
         /* section 18: the lanes of the then arm leave at the else and wait at the scope's pop. The fall-through into the else arm stays (a value the else arm reads is live through the
          * then arm); the edge to the pop keeps what the then arm leaves for the merge live past the else arm, whose definitions only write the else lanes. Without it a then-arm phi copy
          * coalesced with its source lets the else arm's copy end that source's life (csnest_mix: a loop value clobbered inside the loop) */
         s[0] = next;
         for (unsigned q = 0; q < last; q++)
            if (else_of[q] == last && match[q] != ~0u)
               s[1] = blk[match[q]];
      } else {
         s[0] = next;
      }
      if (id == 602 || id == 603)
         skipdst[b] = s[1];
      for (unsigned q = 0; q < 2; q++)
         if (s[q] >= 0 && !(q == 1 && s[1] == s[0]))
            B[b].succ[B[b].nsucc++] = s[q];
      first += B[b].n;
   }
   free(skipdst);
   free(f->blocks[0].ins);
   free(f->blocks);
   f->blocks = B;
   f->nblocks = nb;
   free(match);
   free(else_of);
   free(blk);
   free(lead);
   return true;
}

unsigned agx3_find_loops(const struct agx3_func *f, unsigned *hdr, unsigned *last, unsigned max)
{
   unsigned n = 0;
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned s = 0; s < f->blocks[b].nsucc; s++)
         if ((unsigned)f->blocks[b].succ[s] <= b) {
            if (n < max) {
               hdr[n] = f->blocks[b].succ[s];
               last[n] = b;
            }
            n++;
         }
   return n;
}

/* ---- the validator ---- */
struct vs {
   unsigned nest, push;
   bool loop;
   unsigned nbreak;
   bool has_back;
   int label;  /* label id that the loop's first instruction after the push must be */
   bool apple1, has_else;   /* an if scope pushed with #1 below the top level (oracle e1: only with an op595 else), the op595 seen */
   bool wrap;               /* MSCOLOR5: a group wrapper scope (op603 #1 + op482 skip), see wrap_push */
   int skiplabel;           /* its op482 target: the label that must stand in front of the pop that closes it */
};

/* MSCOLOR5 (oracle v_*_s4, 12 destination-reading blend modes): Apple's 4x blend wraps the 1x destination stage in a per-colour-group scope: `op603 #0, FLAG0, #1` + `op482 #0, <label of its pop>` at ANY nest
 * (the push is always #1, the nest counter adds), 1 to 7 deep, and pops that close several of them (`op597 #2` x3, `#1`).  Hardware-unproven: only accepted behind AGX3_GG_BLENDAPL. */
static bool wrap_push(const struct agx3_instr **L, unsigned n, unsigned k)
{
   const struct agx3_instr *i = L[k];
   return (agx3_opts.gg_mask & AGX3_GG_BLENDAPL) && i->id == 603 && i->ops[1].v != AGX3_FLAGTRUE && i->ops[2].imm == 1 && k + 1 < n && L[k + 1]->id == 482;
}

/* a pop of #want in a stream whose innermost scopes are wrapper scopes: closes those whose amounts add up to want, each skip label standing in front of this pop; NULL = ok */
static const char *wrap_pop(struct vs *st, unsigned *sp, unsigned want, const struct agx3_instr *prev)
{
   unsigned acc = 0, q = *sp;
   while (q > 0 && st[q - 1].wrap && acc < want)
      acc += st[--q].nest;
   if (!acc || acc != want)
      return "does not close the innermost scope";
   for (unsigned z = q; z < *sp; z++)
      if (!(prev && prev->id == AGX3_ID_LABEL && (int)prev->ops[0].v == st[z].skiplabel))
         return "closes a wrapper scope whose op482 does not jump to the label in front of this pop";
   *sp = q;
   return NULL;
}

#define BAD(fmt, ...)                                                           \
   do {                                                                         \
      snprintf(err, errsz, "control flow, instruction %u: " fmt, k, ##__VA_ARGS__); \
      ok = false;                                                               \
   } while (0)

/* section 18 (AGX3C_NEST_APPLE=1): Apple's nest amounts. Over every Apple program in gpudb and the oracle kernels csnest_* (CAPTURE-G-COMPILER.md 17.4 / 18): an if push (602 / 603 with a
 * flag) and its else (595) and pop carry #1, a loop push (602 FLAGTRUE) and its pop #2, a break at the loop's own level (598 / 599) #2, a break issued inside if scopes of the loop
 * op593 #(2 + the if scopes it leaves) (oracle csnest_mix: `op593 #0, FLAG1, #3` inside one #1 scope). The operand is what the scope adds to the lane's nesting counter, so there is
 * no depth limit; the shape rules (flag discipline, back edge, one else per scope, every loop has a break) are those of the depth numbering. */
static bool validate_cf_apple(const struct agx3_instr **L, unsigned n, char *err, size_t errsz)
{
   struct vs st[64];
   unsigned sp = 0;
   bool ok = true;
   for (unsigned k = 0; k < n && ok; k++) {
      const struct agx3_instr *i = L[k];
      unsigned id = i->id;
      const struct agx3_instr *prev = k ? L[k - 1] : NULL;
      if (is_flag_wr(id)) {
         const struct agx3_instr *nx = k + 1 < n ? L[k + 1] : NULL;
         if (i->ops[0].v != 0)
            BAD("op%u writes FLAG%u: only FLAG0 is used", id, i->ops[0].v);
         else if (!nx || !(nx->id == 602 || nx->id == 603 || nx->id == 598 || nx->id == 599 || nx->id == 593) || nx->ops[1].v != i->ops[0].v)
            BAD("the flag written here is not read by the next instruction (a flag live across other code)");
         continue;
      }
      if (id == 602 || id == 603 || id == 598 || id == 599 || id == 593) {
         bool isloop_push = (id == 602 || id == 603) && i->ops[1].v == AGX3_FLAGTRUE;
         if (!isloop_push && !(prev && is_flag_wr(prev->id) && prev->ops[0].v == i->ops[1].v))
            BAD("op%u reads FLAG%u, which the previous instruction did not write", id, i->ops[1].v);
         else if (isloop_push && id == 603)
            BAD("op603 with FLAGTRUE");
         else if (i->ops[0].imm & ~0x80000000ull & ~0x1000000ull && id != 602)
            BAD("op%u carries wait bits that no hardware kernel has there", id);
         else if (id == 593 && i->ops[0].imm)
            BAD("op593 with a wait word (only the 4-byte form `op593 #0, FLAGn, #k` is known)");
      }
      if (!ok)
         break;
      if (id == 602 || id == 603) {
         bool loop = i->ops[1].v == AGX3_FLAGTRUE;
         unsigned nest = (unsigned)i->ops[2].imm;
         if (sp >= 64)
            BAD("more than 64 open scopes");
         else if (nest != (loop ? 2u : 1u))
            BAD("push #%u: Apple's amounts are #1 for an if scope and #2 for a loop", nest);
         if (!ok)
            break;
         st[sp] = (struct vs){nest, k, loop, 0, false, -1, false, false, wrap_push(L, n, k), -1};
         if (loop) {
            const struct agx3_instr *nx = k + 1 < n ? L[k + 1] : NULL;
            if (!nx || nx->id != AGX3_ID_LABEL) {
               BAD("a loop push must be followed by the label of its back edge");
               break;
            }
            st[sp].label = (int)nx->ops[0].v;
         }
         sp++;
      } else if (id == 597) {
         bool multi = sp && st[sp - 1].wrap && st[sp - 1].nest != i->ops[1].imm;
         const char *wp = multi ? wrap_pop(st, &sp, (unsigned)i->ops[1].imm, prev) : NULL;     /* MSCOLOR5: a pop closing several wrapper scopes */
         if (wp)
            BAD("pop #%llu %s", (unsigned long long)i->ops[1].imm, wp);
         else if (multi) {
            if (i->ops[0].imm != AGX3_POP_WORD)
               BAD("op597 operand 0 is %#llx, hardware kernels have %#llx", (unsigned long long)i->ops[0].imm, (unsigned long long)AGX3_POP_WORD);
         } else if (!sp || st[sp - 1].nest != i->ops[1].imm)
            BAD("pop #%llu does not close the innermost scope", (unsigned long long)i->ops[1].imm);
         else if (i->ops[0].imm != AGX3_POP_WORD)
            BAD("op597 operand 0 is %#llx, hardware kernels have %#llx", (unsigned long long)i->ops[0].imm, (unsigned long long)AGX3_POP_WORD);
         else if (st[sp - 1].wrap && !(prev && prev->id == AGX3_ID_LABEL && (int)prev->ops[0].v == st[sp - 1].skiplabel))
            BAD("a wrapper scope whose op482 does not jump to the label in front of its pop");
         else if (st[sp - 1].loop && !st[sp - 1].has_back)
            BAD("loop scope has no back edge");
         else if (st[sp - 1].loop && !(prev && prev->id == 478))
            BAD("the pop of a loop scope is not directly after its back edge (op478)");
         else if (st[sp - 1].loop && st[sp - 1].nbreak == 0)
            BAD("loop scope has no break");
         if (ok && !multi)
            sp--;
      } else if (id == 598 || id == 599 || id == 593) {
         int lq = (int)sp - 1;
         while (lq >= 0 && !st[lq].loop)
            lq--;
         unsigned amount = 2 + (unsigned)(sp - 1 - (unsigned)lq);
         if (lq < 0)
            BAD("break outside a loop scope");
         else if (id != 593 && (unsigned)lq != sp - 1)
            BAD("op%u inside an if scope of the loop: a break there is op593 (oracle csnest_mix)", id);
         else if (id == 593 && (unsigned)lq == sp - 1)
            BAD("op593 at the loop's own level (Apple's code has op599 / op598 #2 there)");
         else if (i->ops[2].imm != amount)
            BAD("break #%llu: it leaves %u if scope(s) and the loop, amount %u", (unsigned long long)i->ops[2].imm, sp - 1 - (unsigned)lq, amount);
         else if (st[lq].has_back)
            BAD("a break after the back edge");
         else
            st[lq].nbreak++;
      } else if (id == 478) {
         const struct agx3_instr *nx = k + 1 < n ? L[k + 1] : NULL;
         unsigned t = ~0u;
         for (unsigned j = 0; j < k; j++)
            if (L[j]->id == AGX3_ID_LABEL && L[j]->ops[0].v == i->ops[1].v)
               t = j;
         if (!sp || !st[sp - 1].loop)
            BAD("op478 outside a loop scope");
         else if (st[sp - 1].has_back)
            BAD("a second back edge in one loop scope");
         else if (t == ~0u || (int)i->ops[1].v != st[sp - 1].label || t != st[sp - 1].push + 1)
            BAD("the back edge must target the label right after its loop push (the first instruction after the push)");
         else if (!nx || nx->id != 597)
            BAD("the back edge is not directly followed by the loop's pop");
         else
            st[sp - 1].has_back = true;
      } else if (id == 482) {
         const struct agx3_instr *pu = k ? L[k - 1] : NULL;
         unsigned t = ~0u;
         for (unsigned j = k + 1; j < n; j++)
            if (L[j]->id == AGX3_ID_LABEL && L[j]->ops[0].v == i->ops[1].v)
               t = j;
         if (!(pu && (pu->id == 602 || pu->id == 603) && pu->ops[1].v != AGX3_FLAGTRUE && pu->ops[2].imm == 1))
            BAD("op482 only right after the push of an if scope (cf_jnone_fwd)");
         else if (sp && st[sp - 1].wrap) {
            if (t == ~0u || t + 1 >= n || L[t + 1]->id != 597)
               BAD("op482 must jump to the label directly in front of a pop");
            else
               st[sp - 1].skiplabel = (int)i->ops[1].v;
         } else if (t == ~0u || t + 1 >= n || L[t + 1]->id != 597 || L[t + 1]->ops[1].imm != 1)
            BAD("op482 must jump to the label directly in front of the pop of its scope");
      } else if (id == 595) {
         if (!sp || st[sp - 1].loop || st[sp - 1].nest != 1 || i->ops[2].imm != 1 || i->ops[1].v != AGX3_FLAGTRUE || i->ops[0].imm != AGX3_POP_WORD)
            BAD("op595 outside the #1 if scope shape of oracle e1");
         else if (st[sp - 1].has_else)
            BAD("a second op595 in one scope");
         else
            st[sp - 1].has_else = true;
      }
   }
   if (ok && sp)
      snprintf(err, errsz, "control flow: %u scope(s) are not closed at the end", sp), ok = false;
   return ok;
}

bool agx3_validate_cf(const struct agx3_func *f, char *err, size_t errsz)
{
   unsigned n = 0;
   for (unsigned b = 0; b < f->nblocks; b++)
      n += f->blocks[b].n;
   const struct agx3_instr **L = malloc((n + 1) * sizeof(*L));
   unsigned q = 0;
   for (unsigned b = 0; b < f->nblocks; b++)
      for (unsigned k = 0; k < f->blocks[b].n; k++)
         L[q++] = &f->blocks[b].ins[k];
   if (agx3_opts.nest_apple) {
      bool r = validate_cf_apple(L, n, err, errsz);
      free(L);
      return r;
   }
   struct vs st[16];
   unsigned sp = 0;
   bool ok = true;
   bool proven = !agx3_opts.allow_unproven;
   for (unsigned k = 0; k < n && ok; k++) {
      const struct agx3_instr *i = L[k];
      unsigned id = i->id;
      const struct agx3_instr *prev = k ? L[k - 1] : NULL;
      /* flag discipline: a flag is written only by the instruction right before its reader, and read once */
      if (is_flag_wr(id)) {
         const struct agx3_instr *nx = k + 1 < n ? L[k + 1] : NULL;
         if (i->ops[0].v != 0)
            BAD("op%u writes FLAG%u: only FLAG0 has hardware precedent", id, i->ops[0].v);
         else if (!nx || !(nx->id == 602 || nx->id == 603 || nx->id == 598 || nx->id == 599) || nx->ops[1].v != i->ops[0].v)
            BAD("the flag written here is not read by the next instruction (a flag live across other code)");
         continue;
      }
      if (id == 602 || id == 603 || id == 598 || id == 599) {
         bool isloop_push = (id == 602 || id == 603) && i->ops[1].v == AGX3_FLAGTRUE;
         if (!isloop_push && !(prev && is_flag_wr(prev->id) && prev->ops[0].v == i->ops[1].v))
            BAD("op%u reads FLAG%u, which the previous instruction did not write", id, i->ops[1].v);
         else if (isloop_push && id == 603)
            BAD("op603 with FLAGTRUE");
         else if (i->ops[0].imm & ~0x80000000ull & ~0x1000000ull && id != 602)
            BAD("op%u carries wait bits that no hardware kernel has there", id);
      }
      if (!ok)
         break;
      if (wrap_push(L, n, k)) {
         /* MSCOLOR5: Apple's group wrapper scope, #1 at any depth */
         if (sp >= 16)
            BAD("more than 16 open scopes");
         else if (sp && !st[sp - 1].wrap)
            BAD("a wrapper scope inside another kind of scope has no oracle form");
         else if (i->ops[0].imm)
            BAD("op603 with a wait word");
         if (!ok)
            break;
         st[sp++] = (struct vs){1, k, false, 0, false, -1, false, false, true, -1};
      } else if (id == 602 || id == 603) {
         bool loop = i->ops[1].v == AGX3_FLAGTRUE;
         unsigned nest = (unsigned)i->ops[2].imm;
         bool in_loop_if = false;
         for (unsigned s = 0; s < sp; s++)
            if (st[s].loop) in_loop_if = true;
         in_loop_if = in_loop_if && !loop && id == 602;      /* g_k_cfloop: an if scope inside a loop scope carries the immediate 1 at any depth */
         bool apple1 = !loop && id == 602 && !in_loop_if && nest == 1 && sp >= 1;   /* oracle s11_oracle e1: Apple pushes every if scope with #1 */
         bool inner_loop = false;
         for (unsigned s2 = 0; s2 < sp; s2++)
            if (st[s2].loop && loop) inner_loop = true;              /* oracle s11_oracle n2: a loop inside a loop is #2 at any structural depth */
         if (sp >= 16 || (in_loop_if || apple1 ? nest != 1 : inner_loop ? nest != 2 : nest != sp + 1))
            BAD("push #%u at structural depth %u: nest numbers are the depth of the scope (1 = outermost)", nest, sp);
         else if (in_loop_if && sp > AGX3_MAX_NEST && proven)
            BAD("an if scope inside a loop more than %u scopes deep (g_k_cfloop shows three if scopes in a loop)", AGX3_MAX_NEST);
         else if (nest > AGX3_MAX_NEST && proven && !in_loop_if)
            BAD("nest %u is deeper than any hardware-passed kernel (cf_nest3 shows 3; E6)", nest);
         else if (id == 603 && nest != 1 && proven)
            BAD("op603 at nest %u has no hardware precedent (only #1: cf_ifnot; E6)", nest);
         else if (proven && loop) {
            unsigned nl = 0;
            for (unsigned s2 = 0; s2 < sp; s2++)
               nl += st[s2].loop;
            if (inner_loop && nl == 1)
               ;            /* a loop inside a loop (with #1 if scopes between): Apple's inner loop #2 (oracle s11_oracle n2) */
            else if (sp > 1 || (sp == 1 && st[0].loop))
               BAD("a loop scope at nest %u / inside a loop has no hardware precedent (E6: only nest 1 or nest 2 directly inside an if)", nest);
         }
         if (!ok)
            break;
         st[sp] = (struct vs){nest, k, loop, 0, false, -1, apple1, false, false, -1};
         if (loop) {
            const struct agx3_instr *nx = k + 1 < n ? L[k + 1] : NULL;
            if (!nx || nx->id != AGX3_ID_LABEL) {
               BAD("a loop push must be followed by the label of its back edge");
               break;
            }
            st[sp].label = (int)nx->ops[0].v;
         }
         sp++;
      } else if (id == 597 && sp && st[sp - 1].wrap) {
         const char *wp = i->ops[0].imm != AGX3_POP_WORD ? "has a wrong operand 0" : wrap_pop(st, &sp, (unsigned)i->ops[1].imm, prev);
         if (wp)
            BAD("pop #%llu %s", (unsigned long long)i->ops[1].imm, wp);
      } else if (id == 597) {
         if (!sp || st[sp - 1].nest != i->ops[1].imm)
            BAD("pop #%llu does not close the innermost scope", (unsigned long long)i->ops[1].imm);
         else if (i->ops[0].imm != AGX3_POP_WORD)
            BAD("op597 operand 0 is %#llx, hardware kernels have %#llx", (unsigned long long)i->ops[0].imm,
                (unsigned long long)AGX3_POP_WORD);
         else if (st[sp - 1].apple1 && !st[sp - 1].has_else && sp <= AGX3_MAX_NEST && proven)
            BAD("an if scope pushed with #1 below the top level without an op595 else (only the oracle e1 shape)");
         else if (st[sp - 1].loop && !st[sp - 1].has_back)
            BAD("loop scope #%u has no back edge", st[sp - 1].nest);
         else if (st[sp - 1].loop && !(prev && prev->id == 478))
            BAD("the pop of loop scope #%u is not directly after its back edge (op478)", st[sp - 1].nest);
         else if (st[sp - 1].loop && st[sp - 1].nbreak == 0 && proven) {
            /* a loop without a break never ends: every kernel here has at least one */
            BAD("loop scope #%u has no break", st[sp - 1].nest);
         }
         if (ok)
            sp--;
      } else if (id == 598 || id == 599) {
         /* hardware-passed: a break at the loop's own level only. A break issued inside a nested if scope (E4: do the broken
          * lanes stay off after that scope's pop?) is accepted by --unproven for the probe listings; the isel never emits it */
         int lq = (int)sp - 1;
         if (!proven)
            while (lq >= 0 && !st[lq].loop)
               lq--;
         if (lq < 0 || !st[lq].loop || (proven && (unsigned)lq != sp - 1))
            BAD("break outside a loop scope or with a nested scope open (E4: a break inside an if scope is not proven)");
         else if (i->ops[2].imm != st[lq].nest)
            BAD("break #%llu: the loop scope is #%u", (unsigned long long)i->ops[2].imm, st[lq].nest);
         else if (st[lq].has_back)
            BAD("a break after the back edge");
         else
            st[lq].nbreak++;
      } else if (id == 478) {
         const struct agx3_instr *nx = k + 1 < n ? L[k + 1] : NULL;
         unsigned t = ~0u;
         for (unsigned j = 0; j < k; j++)
            if (L[j]->id == AGX3_ID_LABEL && L[j]->ops[0].v == i->ops[1].v)
               t = j;
         if (!sp || !st[sp - 1].loop)
            BAD("op478 outside a loop scope");
         else if (st[sp - 1].has_back)
            BAD("a second back edge in loop scope #%u", st[sp - 1].nest);
         else if (t == ~0u || (int)i->ops[1].v != st[sp - 1].label || t != st[sp - 1].push + 1)
            BAD("the back edge must target the label right after its loop push (the first instruction after the push)");
         else if (!nx || nx->id != 597)
            BAD("the back edge is not directly followed by the loop's pop");
         else
            st[sp - 1].has_back = true;
      } else if (id == 482 && proven) {
         /* S7 skip jump: the shape of cf_jnone_fwd (hardware PASS): `op602 #0, FLAG0, #1` then `op482 #0x0, <forward to the pop>`; only after a nest 1 if push, to the label right in front of its pop */
         const struct agx3_instr *pu = k ? L[k - 1] : NULL;
         unsigned t = ~0u;
         for (unsigned j = k + 1; j < n; j++)
            if (L[j]->id == AGX3_ID_LABEL && L[j]->ops[0].v == i->ops[1].v)
               t = j;
         if (sp && st[sp - 1].wrap && pu && pu->id == 603 && pu->ops[2].imm == 1) {
            if (t == ~0u || t + 1 >= n || L[t + 1]->id != 597)
               BAD("op482 must jump to the label directly in front of a pop");
            else
               st[sp - 1].skiplabel = (int)i->ops[1].v;
         } else if (!(pu && (pu->id == 602 || pu->id == 603) && pu->ops[1].v != AGX3_FLAGTRUE && pu->ops[2].imm == 1 && sp == 1 && !st[0].loop))
            BAD("op482 is only proven right after the push of a nest 1 if scope (cf_jnone_fwd)");
         else if (t == ~0u || t + 1 >= n || L[t + 1]->id != 597 || L[t + 1]->ops[1].imm != 1)
            BAD("op482 must jump to the label directly in front of the pop of its scope");
      } else if (id == 595) {
         /* the else of an if scope with #1 (oracle s11_oracle e1: `op595 #0x22200000000, FLAGTRUE, #1`, then the else arm, then the scope's pop) */
         if (!sp || st[sp - 1].loop || st[sp - 1].nest != 1 || i->ops[2].imm != 1 || i->ops[1].v != AGX3_FLAGTRUE || i->ops[0].imm != AGX3_POP_WORD)
            BAD("op595 outside the #1 if scope shape of oracle e1");
         else if (st[sp - 1].has_else)
            BAD("a second op595 in one scope");
         else
            st[sp - 1].has_else = true;
      }
   }
   if (ok && sp)
      snprintf(err, errsz, "control flow: %u scope(s) are not closed at the end", sp), ok = false;
   free(L);
   return ok;
}
