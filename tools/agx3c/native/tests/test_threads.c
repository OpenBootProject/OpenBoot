// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Thread safety of agx3c_compile: N threads compile the same shaders concurrently, many times; every result must equal the single-threaded one.
 *   test_threads N ROUNDS FILE.cso:vs|ps|cs ...        (the key of the vertex shader is the default one: no fetch, base col, vout 1=0) */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx3c.h"

struct job { const char *path; enum agx3c_stage st; void *buf; size_t len; struct agx3c_result ref; struct agx3c_key key; };
static struct job jobs[8];
static unsigned njobs, rounds, bad;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

static void *work(void *arg)
{
   unsigned tid = (unsigned)(size_t)arg;
   for (unsigned r = 0; r < rounds; r++)
      for (unsigned j = 0; j < njobs; j++) {
         struct job *jb = &jobs[(j + tid) % njobs];
         struct agx3c_result o;
         int rc = agx3c_compile(jb->buf, jb->len, AGX3C_INPUT_DXIL, &jb->key, &o);
         int ok = !rc && o.code_size == jb->ref.code_size && !memcmp(o.code, jb->ref.code, o.code_size) &&
                  o.record_size == jb->ref.record_size && (!o.record_size || !memcmp(o.record, jb->ref.record, o.record_size));
         if (!ok) { pthread_mutex_lock(&mu); bad++; fprintf(stderr, "thread %u round %u %s: MISMATCH (%s)\n", tid, r, jb->path, rc ? o.error : "bytes"); pthread_mutex_unlock(&mu); }
         if (!rc) agx3c_result_free(&o);
      }
   return NULL;
}

int main(int argc, char **argv)
{
   unsigned nt = (unsigned)atoi(argv[1]);
   rounds = (unsigned)atoi(argv[2]);
   for (int i = 3; i < argc && njobs < 8; i++) {
      char *c = strrchr(argv[i], ':');
      *c = 0;
      struct job *jb = &jobs[njobs++];
      jb->path = argv[i];
      jb->st = !strcmp(c + 1, "vs") ? AGX3C_STAGE_VS : !strcmp(c + 1, "ps") ? AGX3C_STAGE_PS : AGX3C_STAGE_CS;
      jb->key.stage = jb->st;
      if (jb->st == AGX3C_STAGE_VS) { jb->key.nvout = 1; jb->key.vout[0].nir_slot = 1; jb->key.vout[0].base_varying = 0; }
      if (jb->st == AGX3C_STAGE_CS) jb->key.uav_base = 1;
      FILE *f = fopen(jb->path, "rb");
      fseek(f, 0, SEEK_END); jb->len = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
      jb->buf = malloc(jb->len); if (fread(jb->buf, 1, jb->len, f) != jb->len) return 1; fclose(f);
      if (agx3c_compile(jb->buf, jb->len, AGX3C_INPUT_DXIL, &jb->key, &jb->ref)) { fprintf(stderr, "%s: %s\n", jb->path, jb->ref.error); return 1; }
   }
   pthread_t th[64];
   for (unsigned t = 0; t < nt && t < 64; t++) pthread_create(&th[t], NULL, work, (void *)(size_t)t);
   for (unsigned t = 0; t < nt && t < 64; t++) pthread_join(th[t], NULL);
   printf("%u threads x %u rounds x %u shaders: %u mismatches\n", nt, rounds, njobs, bad);
   return bad != 0;
}
