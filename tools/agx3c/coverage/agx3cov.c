// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3cov: compile ONE shader container through the same entry points the UMD uses (agxumd_rtc.c: key derivation + agx3c_compile) and print one result line:
 *   PASS|FAIL|CRASH <TAB> stage <TAB> phase (key|compile) <TAB> message
 * Compute has no UMD path yet: agx3c_compile directly with the compute key (uav_base 1).
 *   agx3cov vs|ps|cs FILE.dxbc            (run_batch.py runs it per shader, in a child, so a back end abort is one result) */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "agx3c.h"
#include "agxumd_rtc.h"

static const char *g_stage = "?";
static void on_sig(int s)
{
   char b[128];
   int n = snprintf(b, sizeof b, "CRASH\t%s\tcompile\tsignal %d\n", g_stage, s);
   if (write(1, b, (size_t)n) < 0) {}
   _exit(3);
}

static void clean(char *s)
{
   for (; *s; s++) if (*s == '\n' || *s == '\t' || *s == '\r') *s = ' ';
}

int main(int argc, char **argv)
{
   if (argc != 3) { fprintf(stderr, "usage: agx3cov vs|ps|cs FILE\n"); return 2; }
   g_stage = argv[1];
   signal(SIGSEGV, on_sig); signal(SIGABRT, on_sig); signal(SIGFPE, on_sig); signal(SIGBUS, on_sig); signal(SIGILL, on_sig);
   FILE *f = fopen(argv[2], "rb");
   if (!f) { perror(argv[2]); return 2; }
   fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
   void *buf = malloc((size_t)len);
   if (fread(buf, 1, (size_t)len, f) != (size_t)len) return 2;
   fclose(f);
   char why[600] = "";
   if (!strcmp(argv[1], "cs")) {
      struct agx3c_key k; struct agx3c_result r;
      memset(&k, 0, sizeof k); memset(&r, 0, sizeof r);
      k.stage = AGX3C_STAGE_CS; k.compact_slots = 1; k.want_listing = getenv("AGX3COV_LIST") != NULL;
      if (agx3c_compile(buf, (size_t)len, AGX3C_INPUT_DXIL, &k, &r)) { snprintf(why, sizeof why, "%s", r.error); clean(why); printf("FAIL\tcs\tcompile\t%s\n", why); return 1; }
      if (getenv("AGX3COV_OUT")) { FILE *o = fopen(getenv("AGX3COV_OUT"), "wb"); if (o) { fwrite(r.code, 1, r.code_size, o); fclose(o); } }
      if (getenv("AGX3COV_LIST") && r.listing) { FILE *o = fopen(getenv("AGX3COV_LIST"), "w"); if (o) { fputs(r.listing, o); fclose(o); } }
      printf("PASS\tcs\tcompile\t%u instr, %u gprs, tgmem %u, barrier %u\n", r.ninstr, r.num_gprs, r.tgmem_bytes, r.uses_barrier);
      return 0;
   }
   agx_rtc_key key;
   if (!strcmp(argv[1], "vs")) {
      int krc = agx_rtc_vs_key(buf, (size_t)len, &key, why, sizeof why);
      if (krc) {                                        /* the base-template derivation refuses: try the general vertex mode with a synthesized float4 input layout (registers 0..15) */
         agx_rtc_attr_elem lay[16];
         for (unsigned k = 0; k < 16; k++) { lay[k].input_register = k; lay[k].offset = 16 * k; lay[k].dxgi_format = 2; lay[k].slot = 0; }
         char why2[600] = "";
         if (!getenv("AGX3COV_NO_GENERAL") && !agx_rtc_vs_key_general(buf, (size_t)len, lay, 16, NULL, 0, 0, 0, &key, why2, sizeof why2)) krc = 0;
      }
      if (krc) {
         clean(why); printf("FAIL\tvs\tkey\t%s\n", why);
         if (!getenv("AGX3COV_FORCE_KEY")) return 1;
         /* diagnosis: compile anyway with the widest base, to see what else the shader needs besides a key the UMD cannot derive */
         memset(&key, 0, sizeof key); key.stage = AGX_RTC_VS; key.vs_base = 3; key.vs_fetch = 0;
         fflush(stdout);
      }
   } else {
      agx_rtc_pso pso; memset(&pso, 0, sizeof pso);
      pso.num_rt = 1; pso.rtv_format[0] = 28;            /* R8G8B8A8_UNORM */
      if (agx_rtc_ps_key(&pso, &key, why, sizeof why)) { clean(why); printf("FAIL\tps\tkey\t%s\n", why); return 1; }
   }
   agx_rtc *rtc = agx_rtc_create(NULL, NULL);
   const agx_rtc_prog *p = NULL;
   if (agx_rtc_get(rtc, buf, (size_t)len, 1, &key, &p, why, sizeof why)) { clean(why); printf("%s\t%s\tcompile\t%s\n", getenv("AGX3COV_FORCE_KEY") ? "FWD" : "FAIL", argv[1], why); return 1; }
   if (getenv("AGX3COV_FORCE_KEY")) { printf("FWD\t%s\tcompile\tPASS\n", argv[1]); return 0; }
   if (getenv("AGX3COV_OUT")) { FILE *o = fopen(getenv("AGX3COV_OUT"), "wb"); if (o) { fwrite(p->code, 1, p->code_size, o); fclose(o); } }
   printf("PASS\t%s\tcompile\t%u instr, %u gprs\n", argv[1], p->ninstr, p->num_gprs);
   return 0;
}
