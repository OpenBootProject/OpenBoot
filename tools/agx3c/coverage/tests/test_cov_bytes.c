// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Encoded bytes of the instructions the coverage pass added (frcp 3680, frsqrt 3872, fexp2 1294, flog2 2592) against the corpus bytes of Apple-compiled shaders (gpudb insns, hardware-proven ops).
 *   test_cov_bytes cov_rows.tsv      rows: id TAB operands TAB hex ; prints equal / different, exit 1 on any difference or refusal */
#include "../../native/agx3c_native.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

static int parse_tok(const char *t, struct agx3_op *o)
{
   memset(o, 0, sizeof *o);
   char *e;
   if (t[0] == '#') { o->kind = OPK_IMM; o->imm = strtoull(t + 1, &e, 0); return *e == 0; }
   if (t[0] == 'R' && isdigit((unsigned char)t[1])) { o->kind = OPK_SRC; o->v = (uint32_t)strtoul(t + 1, &e, 10); return *e == 0; }
   return 0;
}

int main(int argc, char **argv)
{
   if (argc < 2 || agx3_ref_init(NULL)) return 2;
   FILE *f = fopen(argv[1], "r");
   if (!f) return 2;
   static char line[512];
   int n = 0, eq = 0;
   while (fgets(line, sizeof line, f)) {
      if (line[0] == '#') continue;
      char *id = strtok(line, "\t"), *ops = strtok(NULL, "\t"), *hex = strtok(NULL, "\t\n");
      if (!id || !ops || !hex) continue;
      struct agx3_instr ins; memset(&ins, 0, sizeof ins);
      ins.id = (uint16_t)atoi(id);
      for (char *tok = strtok(ops, ","); tok; tok = strtok(NULL, ",")) if (ins.nops >= AGX3_MAX_OPS || !parse_tok(tok, &ins.ops[ins.nops++])) { printf("unparsed %s\n", tok); return 1; }
      uint8_t got[32];
      int l = agx3c_encode_instr(&ins, 0, got);
      char gh[80] = "";
      for (int i = 0; i < l; i++) sprintf(gh + 2 * i, "%02x", got[i]);
      n++;
      if (l && !strcmp(gh, hex)) eq++;
      else printf("DIFF op%s want %s got %s\n", id, hex, l ? gh : "(refused)");
   }
   printf("rows %d equal %d\n", n, eq);
   return n == 0 || eq != n;
}
bool agx3_is_pseudo(unsigned id) { (void)id; return false; }
