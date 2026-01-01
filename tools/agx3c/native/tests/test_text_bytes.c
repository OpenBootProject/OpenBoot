// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Item 2 test: every instruction text of the compiler corpus (tools/agx3enc corpus compiler.tsv: group, source, id, black-box hex, text) is parsed to the typed form
 * (opcode id + operands as the back end holds them), encoded by the C encoder through agx3c_encode_instr, and compared with the black box's bytes.
 *   test_text_bytes compiler.tsv     prints: rows, equal, refused, different (and the first differing rows) */
#include "../agx3c_native.h"
#include <ctype.h>
#include <stdio.h>

static const char *const SRN[16] = {"SR_TP_IN_GRID_X","SR_TP_IN_GRID_Y","SR_TP_IN_GRID_Z","SR_TG_X","SR_TG_Y","SR_TG_Z","SR_LOCAL_X","SR_LOCAL_Y","SR_LOCAL_Z","SR_TG_X_SIZE","SR_TG_Y_SIZE","SR_TG_Z_SIZE","SR_LIN_ID","SR_BACKFACE","SR_VERTEXID","SR_INSTID"};

static int parse_tok(const char *t, struct agx3_op *o)
{
   memset(o, 0, sizeof *o);
   char *e;
   if (t[0] == '#') {
      o->kind = OPK_IMM;
      o->imm = t[1] == '-' ? (uint64_t)strtoll(t + 1, &e, 0) : strtoull(t + 1, &e, 0);
      return *e == 0;
   }
   if (t[0] == 'R' && isdigit((unsigned char)t[1])) {
      unsigned long n = strtoul(t + 1, &e, 10);
      o->kind = OPK_SRC; o->v = (uint32_t)n;
      if (*e == 'L' && !e[1]) o->half = 1;
      else if (*e == 'H' && !e[1]) o->half = 2;
      else if (*e == '_') { unsigned cnt = 1; while (e[0] == '_' && e[1] == 'R') { strtoul(e + 2, &e, 10); cnt++; } o->ntup = (uint8_t)cnt; if (*e) return 0; }
      else if (*e) return 0;
      return 1;
   }
   if (t[0] == 'U' && isdigit((unsigned char)t[1])) {
      o->kind = OPK_UNI; o->v = (uint32_t)strtoul(t + 1, &e, 10);
      if (*e != '/') return 0;
      o->imm = strtoull(e + 1, &e, 10);
      return *e == 0;
   }
   if (!strcmp(t, "FLAGTRUE")) { o->kind = OPK_FLAG; o->v = AGX3_FLAGTRUE; return 1; }
   if (!strncmp(t, "FLAG", 4)) { o->kind = OPK_FLAG; o->v = (uint32_t)atoi(t + 4); return 1; }
   for (unsigned k = 0; k < 16; k++)
      if (!strcmp(t, SRN[k])) { o->kind = OPK_SR; o->v = k; return 1; }
   return 0;
}

int main(int argc, char **argv)
{
   if (argc < 2) return 2;
   if (agx3_ref_init(NULL)) { fprintf(stderr, "image\n"); return 1; }
   FILE *f = fopen(argv[1], "r");
   if (!f) return 1;
   static char line[1 << 14];
   long n = 0, eq = 0, refuse = 0, diff = 0, skip = 0, shown = 0;
   while (fgets(line, sizeof line, f)) {
      char *fld[5]; char *p = line;
      for (int i = 0; i < 5; i++) { fld[i] = p; char *t = strchr(p, '\t'); if (!t) { for (int j = i + 1; j < 5; j++) fld[j] = p + strlen(p); break; } *t = 0; p = t + 1; }
      char *nl = strchr(fld[4], '\n'); if (nl) *nl = 0;
      n++;
      struct agx3_instr ins; memset(&ins, 0, sizeof ins);
      char *tx = fld[4];
      if (strncmp(tx, "op", 2)) { skip++; continue; }
      ins.id = (uint16_t)strtoul(tx + 2, &tx, 10);
      while (*tx == ' ') tx++;
      int bad = 0;
      while (*tx && !bad) {
         char *c = strchr(tx, ',');
         char tok[64]; size_t l = c ? (size_t)(c - tx) : strlen(tx);
         if (l >= sizeof tok) { bad = 1; break; }
         memcpy(tok, tx, l); tok[l] = 0;
         if (ins.nops >= AGX3_MAX_OPS || !parse_tok(tok, &ins.ops[ins.nops++])) bad = 1;
         tx = c ? c + 1 : tx + l;
         while (*tx == ' ') tx++;
      }
      if (bad) { skip++; if (shown++ < 5) printf("unparsed: %s\n", fld[4]); continue; }
      uint8_t got[32];
      int l = agx3c_encode_instr(&ins, 0, got);
      char want[64]; strncpy(want, fld[3], sizeof want - 1); want[63] = 0;
      char gh[80] = "";
      for (int i = 0; i < l; i++) sprintf(gh + 2 * i, "%02x", got[i]);
      if (!l) { refuse++; if (shown++ < 400) printf("REFUSE %s\n", fld[4]); }
      else if (!strcmp(gh, want)) eq++;
      else { diff++; if (shown++ < 400) printf("DIFF %s  bb=%s  c=%s\n", fld[4], want, gh); }
   }
   printf("rows %ld  equal %ld  refused %ld  different %ld  skipped(non-instruction) %ld\n", n, eq, refuse, diff, skip);
   return diff != 0;
}
/* link stubs: the test does not use the back end, only the emitter */
bool agx3_is_pseudo(unsigned id) { (void)id; return false; }
