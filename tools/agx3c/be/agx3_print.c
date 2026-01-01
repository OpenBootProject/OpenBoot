// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The listing printer (agx3asm / interp/textasm.py syntax) and a reader for the same syntax. */
#include <ctype.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "agx3_ir.h"

static void print_op(FILE *f, const struct agx3_func *fn, const struct agx3_op *o)
{
   switch (o->kind) {
   case OPK_IMM:
      fprintf(f, "#0x%" PRIx64, o->imm);
      break;
   case OPK_DST:
   case OPK_SRC:
   {
      unsigned r = (fn->reg ? fn->reg[o->v] : o->v) + o->off;
      if (o->ntup > 1) {
         for (unsigned q = 0; q < o->ntup; q++)
            fprintf(f, "%sR%u", q ? "_" : "", r + q);
      } else
         fprintf(f, "R%u%s", r, o->half == 1 ? "L" : o->half == 2 ? "H" : "");
      break;
   }
   case OPK_UNI:
      fprintf(f, "U%u/%" PRIu64, o->v, o->imm);
      break;
   case OPK_SR:
      fputs(agx3_sr_name(o->v), f);
      break;
   case OPK_FLAG:
      if (o->v == AGX3_FLAGTRUE)
         fputs("FLAGTRUE", f);
      else
         fprintf(f, "FLAG%u", o->v);
      break;
   case OPK_LABEL:
      fprintf(f, "@L%u", o->v);
      break;
   }
}

void agx3_print_instr(FILE *f, const struct agx3_func *fn, const struct agx3_instr *i)
{
   if (i->id == AGX3_ID_LABEL) {
      fprintf(f, "L%u:\n", i->ops[0].v);
      return;
   }
   if (agx3_is_pseudo(i->id)) {      /* never reaches a listing after the post-RA lowering; shown as a comment in debug output */
      fprintf(f, i->id == AGX3_ID_VFETCH ? "; vfetch" : i->id == AGX3_ID_VUSE ? "; vuse" : "; qbuild");
      for (unsigned k = 0; k < i->nops; k++) {
         fputs(k ? ", " : " ", f);
         print_op(f, fn, &i->ops[k]);
      }
      fputc('\n', f);
      return;
   }
   fprintf(f, "op%u", i->id);
   for (unsigned k = 0; k < i->nops; k++) {
      fputs(k ? ", " : " ", f);
      print_op(f, fn, &i->ops[k]);
   }
   /* S6: the value (web) a stack access belongs to travels in a comment: `; web N` (N = the virtual register of the spilled value) */
   if (agx3_is_stack_op(i->id) && i->nops == 5) {
      unsigned w = i->id == 615 ? i->ops[1].reg : i->ops[3].reg;
      if (w)
         fprintf(f, "  ; web %u", w - 1);
   }
   fputc('\n', f);
}

void agx3_print_func(FILE *f, const struct agx3_func *fn, const char *header)
{
   if (header)
      fputs(header, f);
   for (unsigned b = 0; b < fn->nblocks; b++)
      for (unsigned k = 0; k < fn->blocks[b].n; k++)
         agx3_print_instr(f, fn, &fn->blocks[b].ins[k]);
}

/* ---- reader ---- */
static char *trim_ptr(char *s)
{
   while (isspace((unsigned char)*s))
      s++;
   return s;
}

static char *trim(char *s)
{
   while (isspace((unsigned char)*s))
      s++;
   char *e = s + strlen(s);
   while (e > s && isspace((unsigned char)e[-1]))
      *--e = 0;
   return s;
}

/* `R5` / `R5L`: the register number is the virtual register (the S1 text convention). S4 test syntax `v7@R5`: virtual register 7
 * allocated to R5 (to write hand-made allocations for `agx3c ra-validate`, including wrong ones). */
static bool parse_reg(const char *t, struct agx3_op *o, unsigned kind)
{
   char *end;
   if (t[0] == 'v' && isdigit((unsigned char)t[1])) {
      unsigned long vv = strtoul(t + 1, &end, 10);
      if (end[0] != '@' || end[1] != 'R' || !isdigit((unsigned char)end[2]))
         return false;
      unsigned long rr = strtoul(end + 2, &end, 10);
      if ((end[0] == 'L' || end[0] == 'H') && !end[1]) {
         o->half = end[0] == 'L' ? 1 : 2;
         end++;
      }
      if (*end)
         return false;
      o->kind = kind;
      o->v = (uint32_t)vv;
      o->reg = (uint32_t)rr;
      return true;
   }
   if (t[0] != 'R' || !isdigit((unsigned char)t[1]))
      return false;
   unsigned long n = strtoul(t + 1, &end, 10);
   if (end[0] == '_' && end[1] == 'R') {      /* a pair / quad R4_R5_R6_R7: the first register names it */
      unsigned cnt = 1;
      unsigned long prev = n;
      while (end[0] == '_' && end[1] == 'R') {
         char *e2;
         unsigned long nx = strtoul(end + 2, &e2, 10);
         if (e2 == end + 2 || nx != prev + 1)
            return false;
         prev = nx;
         cnt++;
         end = e2;
      }
      if (*end || (cnt != 2 && cnt != 4))
         return false;
      o->ntup = cnt;
   } else if ((end[0] == 'L' || end[0] == 'H') && !end[1]) {
      o->half = end[0] == 'L' ? 1 : 2;
      end++;
   }
   if (*end)
      return false;
   o->kind = kind;
   o->v = o->reg = (uint32_t)n;
   return true;
}

bool agx3_parse_listing(const char *text, struct agx3_func *f, char *err, size_t errsz)
{
   char *copy = strdup(text), *save = NULL;
   unsigned lineno = 0, cur = 0;
   bool ok = true;
   bool explicit_succ[64] = {false};
   for (char *line = strtok_r(copy, "\n", &save); line && ok; line = strtok_r(NULL, "\n", &save)) {
      lineno++;
      char *sc = strchr(line, ';');
      long web = -1;
      if (sc) {
         char *wp = strstr(sc, "web ");
         if (wp && wp == trim_ptr(sc + 1))
            web = strtol(wp + 4, NULL, 10);
         *sc = 0;
      }
      line = trim(line);
      if (!*line)
         continue;
      /* test-only control-flow directives: `block` starts a new block (fall-through edge unless the
       * previous block has `succ N` lines); `succ N` adds an edge to block N */
      if (!strcmp(line, "block")) {
         if (cur + 1 >= 64) {
            snprintf(err, errsz, "line %u: too many blocks", lineno);
            ok = false;
            break;
         }
         cur = agx3_new_block(f);
         continue;
      }
      if (!strncmp(line, "frame ", 6)) {   /* test-only: `frame N` = the declared stack frame in words (specTPR A = B) */
         f->frame_words = (unsigned)atoi(line + 6);
         continue;
      }
      if (!strncmp(line, "class ", 6)) {   /* test-only: `class V pair|quad|half|r32` sets the register class of virtual register V */
         unsigned vv;
         char nm[16];
         if (sscanf(line + 6, "%u %15s", &vv, nm) != 2 || vv > 100000) {
            snprintf(err, errsz, "line %u: bad class directive", lineno);
            ok = false;
            break;
         }
         unsigned c = !strcmp(nm, "pair") ? RC_PAIR : !strcmp(nm, "quad") ? RC_QUAD : !strcmp(nm, "half") ? RC_H16 : RC_R32;
         if (vv + 1 > f->vclass_n) {
            f->vclass = realloc(f->vclass, vv + 1);
            memset(f->vclass + f->vclass_n, RC_R32, vv + 1 - f->vclass_n);
            f->vclass_n = vv + 1;
         }
         f->vclass[vv] = c;
         if (vv + 1 > f->nvregs)
            f->nvregs = vv + 1;
         continue;
      }
      if (!strncmp(line, "succ ", 5)) {
         struct agx3_block *b = &f->blocks[cur];
         if (b->nsucc >= 2) {
            snprintf(err, errsz, "line %u: at most two successors", lineno);
            ok = false;
            break;
         }
         b->succ[b->nsucc++] = atoi(line + 5);
         explicit_succ[cur] = true;
         continue;
      }
      if (line[0] == 'L' && isdigit((unsigned char)line[1])) {   /* label line `L12:` */
         char *end;
         unsigned long id = strtoul(line + 1, &end, 10);
         if (strcmp(end, ":")) {
            snprintf(err, errsz, "line %u: bad label line: %s", lineno, line);
            ok = false;
            break;
         }
         struct agx3_op lo = OP_L((unsigned)id);
         agx3_emit(f, cur, AGX3_ID_LABEL, 1, &lo);
         continue;
      }
      if (strncmp(line, "op", 2) || !isdigit((unsigned char)line[2])) {
         snprintf(err, errsz, "line %u: not an opNNNNN line: %s", lineno, line);
         ok = false;
         break;
      }
      char *rest, *id_end;
      unsigned id = (unsigned)strtoul(line + 2, &id_end, 10);
      rest = trim(id_end);
      const struct agx3_opinfo *oi = agx3_opinfo(id);
      if (!oi) {
         snprintf(err, errsz, "line %u: op%u is not in the back end's table", lineno, id);
         ok = false;
         break;
      }
      struct agx3_op ops[AGX3_MAX_OPS];
      unsigned n = 0;
      memset(ops, 0, sizeof(ops));
      char *tsave = NULL;
      for (char *tok = strtok_r(rest, ",", &tsave); tok; tok = strtok_r(NULL, ",", &tsave)) {
         tok = trim(tok);
         if (n >= AGX3_MAX_OPS || !oi->pattern[n]) {
            snprintf(err, errsz, "line %u: too many operands for op%u", lineno, id);
            ok = false;
            break;
         }
         char c = oi->pattern[n];
         struct agx3_op *o = &ops[n];
         bool good = false;
         if (c == 'd')
            good = parse_reg(tok, o, OPK_DST);
         else if ((c == 's') && tok[0] == 'U') {      /* S6: a uniform window as a source operand */
            unsigned a, w;
            good = sscanf(tok, "U%u/%u", &a, &w) == 2;
            o->kind = OPK_UNI;
            o->v = a;
            o->imm = w;
         } else if (c == 's' || c == 'S')
            good = parse_reg(tok, o, OPK_SRC);
         else if (c == 'B' || c == 'W') {
            unsigned a, w;
            good = sscanf(tok, "U%u/%u", &a, &w) == 2;
            o->kind = OPK_UNI;
            o->v = a;
            o->imm = w;
         } else if (c == 'r') {
            int sr = agx3_sr_from_name(tok);
            good = sr >= 0;
            o->kind = OPK_SR;
            o->v = sr;
         } else if (c == 'F' || c == 'f') {
            unsigned n;
            o->kind = OPK_FLAG;
            if (!strcmp(tok, "FLAGTRUE")) {
               o->v = AGX3_FLAGTRUE;
               good = c == 'F';
            } else {
               good = sscanf(tok, "FLAG%u", &n) == 1;
               o->v = n;
            }
         } else if (c == 'L') {
            unsigned n;
            o->kind = OPK_LABEL;
            good = sscanf(tok, "@L%u", &n) == 1;
            o->v = n;
         } else if (c == '#') {
            char *end;
            good = tok[0] == '#';
            o->kind = OPK_IMM;
            o->imm = strtoull(tok + 1, &end, 0);
            good = good && !*end;
         }
         if (!good) {
            snprintf(err, errsz, "line %u: bad operand '%s' (pattern %s)", lineno, tok, oi->pattern);
            ok = false;
            break;
         }
         n++;
      }
      if (!ok)
         break;
      if (n != strlen(oi->pattern)) {
         snprintf(err, errsz, "line %u: op%u takes %zu operands, got %u", lineno, id,
                  strlen(oi->pattern), n);
         ok = false;
         break;
      }
      for (unsigned k = 0; k < n; k++)
         if (ops[k].kind == OPK_DST || ops[k].kind == OPK_SRC)
            if (ops[k].v + 1 > f->nvregs)
               f->nvregs = ops[k].v + 1;
      if (web >= 0 && agx3_is_stack_op(id) && n == 5)
         ops[id == 615 ? 1 : 3].reg = (uint32_t)web + 1;
      agx3_emit(f, cur, id, n, ops);
   }
   free(copy);
   if (ok) {      /* vreg -> register as the text gives it (first occurrence; the S4 validator checks the others) */
      free(f->reg);
      f->reg = malloc((f->nvregs + 1) * sizeof(unsigned));
      for (unsigned v = 0; v <= f->nvregs; v++)
         f->reg[v] = ~0u;
      for (unsigned b = 0; b < f->nblocks; b++)
         for (unsigned k = 0; k < f->blocks[b].n; k++)
            for (unsigned q = 0; q < f->blocks[b].ins[k].nops; q++) {
               struct agx3_op *o = &f->blocks[b].ins[k].ops[q];
               if ((o->kind == OPK_DST || o->kind == OPK_SRC) && f->reg[o->v] == ~0u)
                  f->reg[o->v] = o->reg;
            }
      for (unsigned v = 0; v <= f->nvregs; v++)
         if (f->reg[v] != ~0u && f->reg[v] + 1 > f->num_gprs)
            f->num_gprs = f->reg[v] + 1;
   }
   if (ok && f->nblocks == 1 && agx3_func_has_cf(f))
      return agx3_cf_build(f, err, errsz);   /* a control-flow listing without `block` directives: derive blocks and edges */
   for (unsigned b = 0; ok && b + 1 < f->nblocks; b++)
      if (!explicit_succ[b]) {
         f->blocks[b].succ[0] = b + 1;
         f->blocks[b].nsucc = 1;
      }
   return ok;
}
