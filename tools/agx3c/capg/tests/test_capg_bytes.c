// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Byte-exact test of the encodings added from the capture session G (CAPTURE-G-COMPILER.md): every row of capg_rows.tsv is an instruction of an Apple-compiled program of the M5 captures
 * (id TAB operands TAB hex TAB case@offset); agx3c_encode_instr must reproduce the hex (hex "-": it must refuse).   test_capg_bytes capg_rows.tsv */
#include "../../native/agx3c_native.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int parse_tok(char *t, struct agx3_op *o)
{
   char *e;
   memset(o, 0, sizeof *o);
   if (t[0] == '#') { o->kind = OPK_IMM; o->imm = strtoull(t + 1, &e, 0); return *e == 0; }
   if (!strncmp(t, "FLAGTRUE", 8)) { o->kind = OPK_FLAG; o->v = AGX3_FLAGTRUE; return 1; }
   if (!strncmp(t, "FLAG", 4)) { o->kind = OPK_FLAG; o->v = (uint32_t)strtoul(t + 4, &e, 10); return *e == 0; }
   if (!strncmp(t, "SR_", 3)) { int s = agx3_sr_from_name(t); if (s < 0) return 0; o->kind = OPK_SR; o->v = (uint32_t)s; return 1; }
   if (t[0] == 'U' && isdigit((unsigned char)t[1])) { o->kind = OPK_UNI; o->v = (uint32_t)strtoul(t + 1, &e, 10); if (*e == 'H') { o->half = 2; e++; } if (*e != '/') return 0; o->imm = strtoull(e + 1, &e, 10); return *e == 0; }   /* U<k>H/2: the high 16-bit half (section 13) */
   { unsigned a, b, c3; int nn = 0;   /* GG2B3: R<n>L_R<n>H_R<n+1>L, the three-half destination of op493 (cube major axis: a pair plus a half): ntup 2, half 3 */
     if (sscanf(t, "R%uL_R%uH_R%uL%n", &a, &b, &c3, &nn) == 3 && a == b && c3 == a + 1 && !t[nn]) { o->kind = OPK_SRC; o->v = a; o->ntup = 2; o->half = 3; return 1; } }
   if (t[0] == 'R' && isdigit((unsigned char)t[1])) {
      o->kind = OPK_SRC; o->v = (uint32_t)strtoul(t + 1, &e, 10);
      if (*e == 'L' && !e[1]) { o->half = 1; return 1; }
      if (*e == 'H' && !e[1]) { o->half = 2; return 1; }
      if (*e == '_') { unsigned n = 1; char *p = e; while (*p == '_') { n++; p = strchr(p + 1, 'R'); if (!p) return 0; while (*p && *p != '_') p++; } o->ntup = (uint8_t)n; return 1; }
      return *e == 0;
   }
   return 0;
}

int main(int argc, char **argv)
{
   if (argc < 2 || agx3_ref_init(NULL)) return 2;
   FILE *f = fopen(argv[1], "r");
   if (!f) return 2;
   static char line[1024];
   int n = 0, eq = 0;
   while (fgets(line, sizeof line, f)) {
      if (line[0] == '#') continue;
      char *id = strtok(line, "\t"), *ops = strtok(NULL, "\t"), *hex = strtok(NULL, "\t"), *src = strtok(NULL, "\t\n");
      if (!id || !ops || !hex) continue;
      struct agx3_instr ins; memset(&ins, 0, sizeof ins);
      ins.id = (uint16_t)atoi(id);
      char buf[512]; strcpy(buf, ops);
      char *sp = NULL;
      for (char *tok = strtok_r(buf, ",", &sp); tok; tok = strtok_r(NULL, ",", &sp)) {
         while (*tok == ' ') tok++;
         if (ins.nops >= AGX3_MAX_OPS || !parse_tok(tok, &ins.ops[ins.nops++])) { printf("unparsed %s in op%s\n", tok, id); ins.id = 0; break; }
      }
      if (!ins.id) continue;
      uint8_t got[32];
      int l = agx3c_encode_instr(&ins, 0, got);
      char gh[80] = "";
      for (int i = 0; i < l; i++) sprintf(gh + 2 * i, "%02x", got[i]);
      n++;
      if (!strcmp(hex, "-") ? !l : l && !strcmp(gh, hex)) eq++;   /* hex "-": the encoder must refuse the row */
      else printf("DIFF op%s %s want %s got %s (%s)\n", id, ops, hex, l ? gh : "(refused)", src ? src : "");
   }
   printf("rows %d equal %d\n", n, eq);
   return n == 0 || eq != n;
}
bool agx3_is_pseudo(unsigned id) { (void)id; return false; }
static const char *sr_names[] = {[SR_TP_IN_GRID_X] = "SR_TP_IN_GRID_X", [SR_TP_IN_GRID_Y] = "SR_TP_IN_GRID_Y", [SR_TP_IN_GRID_Z] = "SR_TP_IN_GRID_Z", [SR_INSTVAL] = "SR_INSTVAL", [SR_CVGINFO] = "SR_CVGINFO"};
const char *agx3_sr_name(unsigned sr) { return sr < SR_COUNT && sr_names[sr] ? sr_names[sr] : "SR_?"; }
int agx3_sr_from_name(const char *name) { for (unsigned i = 0; i < SR_COUNT; i++) if (sr_names[i] && !strcmp(name, sr_names[i])) return (int)i; return -1; }
