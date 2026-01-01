// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* HIRESFIX (LDIDXENC retired, HIRES-DECODE.md): the single-result Load op16349 #0x800000002904 with a dense texture state index >= 8.
 * The old black-box port wrote a 14-byte form with destination R0 for every such index; the template encoder writes Apple's own 8 / 10-byte rows
 * (capg_rows_ldidx.tsv: 98 byte-exact rows from the M1 oracle G17X, fs_buf49 idx 0..0x30 and fs_mix idx 0x31..0x61); unconditional since GGRETIRE6.
 * Checks: every row of capg_rows_ldidx.tsv encodes to its Apple bytes and the 6 rows of ldidx_long_forms.tsv to our decode-equivalent 10-byte form.
 *   make -C tools/agx3c/native OUT=... test_ldidx */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx3c_native.h"
#include "agx3_ir.h"

static int nfail, nrow;

static int enc1(const char *text, uint64_t mask, uint8_t *out, size_t *len)
{
   char full[2048], err[256];
   snprintf(full, sizeof full, "%s\nop706 #0x0\n", text);
   struct agx3_func fn;
   agx3_func_init(&fn);
   struct agx3c_prog p = {0};
   struct agx3c_bytes b = {0};
   memset(&agx3_opts, 0, sizeof agx3_opts);
   agx3_opts.st_ld_gap = AGX3_ST_LD_GAP_DEFAULT;
   agx3c_enc_gg = mask;
   int ok = agx3_parse_listing(full, &fn, err, sizeof err) && agx3c_prog_from_func(&p, &fn) && agx3c_assemble(&p, &b, err, sizeof err);
   if (!ok) { printf("assemble failed: %s: %s\n", text, err); nfail++; return 0; }
   memcpy(out, b.data, b.len < 64 ? b.len : 64);
   *len = b.len;
   agx3c_bytes_free(&b); agx3c_prog_free(&p); agx3_func_free(&fn);
   return 1;
}

static int hexb(const char *h, uint8_t *o)
{
   int n = 0;
   for (; h[0] && h[1] && h[0] != '\t'; h += 2) { unsigned v; sscanf(h, "%2x", &v); o[n++] = v; }
   return n;
}

static void run_file(const char *path)
{
   FILE *f = fopen(path, "r");
   if (!f) { printf("no rows file %s\n", path); nfail++; return; }
   char line[2048];
   while (fgets(line, sizeof line, f)) {
      if (line[0] == '#') continue;
      char *t1 = strchr(line, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL, *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
      if (!t3) continue;
      *t1 = *t2 = *t3 = 0;
      char text[1024];
      snprintf(text, sizeof text, "op%s %s", line, t1 + 1);
      uint8_t want[32], got[64];
      size_t gl;
      int wl = hexb(t2 + 1, want);
      nrow++;
      /* the program is one instruction + op706 (+ alignment): the first wl bytes are the Load */
      if (enc1(text, 0, got, &gl)) {
         if (gl < (size_t)wl || memcmp(got, want, wl)) { printf("FAIL: %s\n  want %.*s got ", text, wl * 2, t2 + 1); for (size_t k = 0; k < gl; k++) printf("%02x", got[k]); printf("\n"); nfail++; }
      }
   }
   fclose(f);
}

int main(int argc, char **argv)
{
   agx3c_native_init();
   run_file(argc > 1 ? argv[1] : "tools/agx3c/capg/tests/capg_rows_ldidx.tsv");
   run_file(argc > 2 ? argv[2] : "tools/agx3c/capg/tests/ldidx_long_forms.tsv");
   printf("%s: %d rows, %d failures\n", nfail ? "FAIL" : "PASS", nrow, nfail);
   return nfail != 0;
}
