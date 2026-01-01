// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Labels and alignment: listing files (X.agx3s of the kernel hand-over, with their black-box bytes X.bin from asm/kernelbytes.py) -> agx3_parse_listing -> typed program -> agx3c_assemble
 * (+ the alignment nop) must equal X.bin. Covers the jump displacement iteration and the end alignment rule, which the five shaders do not exercise.
 *   test_listing X.agx3s ...      (X.bin next to each) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx3c_native.h"

int main(int argc, char **argv)
{
   agx3c_native_init();
   unsigned ok = 0, bad = 0, skip = 0;
   for (int a = 1; a < argc; a++) {
      char binp[1024];
      snprintf(binp, sizeof binp, "%s", argv[a]);
      char *dot = strrchr(binp, '.');
      strcpy(dot, ".bin");
      FILE *f = fopen(argv[a], "rb"), *g = fopen(binp, "rb");
      if (!f || !g) { skip++; if (f) fclose(f); if (g) fclose(g); continue; }
      fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
      char *text = calloc(1, n + 1); if (fread(text, 1, n, f) != (size_t)n) return 1; fclose(f);
      fseek(g, 0, SEEK_END); long bl = ftell(g); fseek(g, 0, SEEK_SET);
      uint8_t *want = malloc(bl); if (fread(want, 1, bl, g) != (size_t)bl) return 1; fclose(g);
      struct agx3_func fn; char err[256];
      agx3_func_init(&fn);
      struct agx3c_prog p = {0};
      struct agx3c_bytes b = {0};
      if (!agx3_parse_listing(text, &fn, err, sizeof err) || !agx3c_prog_from_func(&p, &fn)) { printf("%s: parse failed: %s\n", argv[a], err); bad++; goto next; }
      if (!agx3c_assemble(&p, &b, err, sizeof err)) { printf("%s: %s\n", argv[a], err); bad++; goto next; }
      if (agx3c_align_end(&p, &b)) { agx3c_bytes_free(&b); if (!agx3c_assemble(&p, &b, err, sizeof err)) { printf("%s: %s\n", argv[a], err); bad++; goto next; } }
      if ((long)b.len == bl && !memcmp(b.data, want, bl)) ok++;
      else { printf("%s: DIFFERENT (%zu bytes, want %ld)\n", argv[a], b.len, bl); bad++; }
next:
      agx3c_bytes_free(&b); agx3c_prog_free(&p); agx3_func_free(&fn); free(text); free(want);
   }
   printf("listings equal %u, different %u, skipped %u\n", ok, bad, skip);
   return bad != 0;
}
