// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S0: builds the test kernels with nir_builder, runs the stage-1 NIR pipeline,
 * validates and prints them; runs the differential check (C reference vs NIR evaluation vs
 * NIR constant folding); writes the machine-readable dump for the later interpreter stage.
 *
 *   agx3c_dump list
 *   agx3c_dump nir   [kNN|all]                 raw and lowered NIR text on stdout
 *   agx3c_dump check [kNN|all] [--seeds N]     differential check, exit status 1 on any failure
 *   agx3c_dump json  [kNN|all] --out DIR [--seeds N]   DIR/kNN.json, kNN.raw.nir, kNN.nir
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "nir.h"
#include "nir_builder.h"
#include "agx3c_kernels.h"
#include "agx3c_ref_float.h"
#include "agx3c_eval.h"

#define NSEEDS_DEFAULT 200
#define JSON_SEEDS_DEFAULT 200

/* ---- inputs: kernels/agx3c_io.c (the generator moved there unchanged; S5 gives kernels their own geometry and extra buffers) ---- */

struct kio {
   uint32_t *x[AGX3C_MAX_SLOTS];     /* slot 0, 2.. inputs */
   uint32_t *out;
   unsigned nout;
   uint32_t args[16];                /* S6 */
};

static void kio_alloc(const struct agx3c_kernel *k, struct kio *io)
{
   memset(io, 0, sizeof *io);
   unsigned nb = k->nbuf < 3 ? 3 : k->nbuf;
   io->x[0] = calloc(agx3c_k_in_words(k), 4);
   for (unsigned s = 2; s < nb; s++)
      io->x[s] = calloc(agx3c_k_xin_words(k), 4);
   io->nout = k->nout;
   io->out = calloc(k->nout + 1, 4);
}

static void kio_free(struct kio *io)
{
   for (unsigned s = 0; s < AGX3C_MAX_SLOTS; s++)
      free(io->x[s]);
   free(io->out);
}

/* ---- kernel construction --------------------------------------------------------------- */

static nir_shader *build_lowered(const struct agx3c_kernel *k, bool verbose)
{
   nir_shader *s = k->build();
   if (!agx3c_run_pipeline(s, verbose || getenv("AGX3C_VERBOSE"))) {
      fprintf(stderr, "%s: pipeline failed\n", k->name);
      exit(1);
   }
   return s;
}

static const struct agx3c_kernel *find(const char *name)
{
   for (unsigned i = 0; i < agx3c_kernel_count; i++)
      if (!strcmp(agx3c_kernel_table[i]->name, name))
         return agx3c_kernel_table[i];
   return NULL;
}

/* ---- evaluation helpers ---------------------------------------------------------------- */

enum oracle { O_EVAL_RAW, O_EVAL_LOW, O_FOLD_RAW, O_FOLD_LOW };
static const char *oracle_name[] = {"eval(raw NIR)", "eval(lowered NIR)", "fold(raw NIR)",
                                    "fold(lowered NIR)"};

static bool run_oracle(enum oracle o, const struct agx3c_kernel *k, nir_shader *raw,
                       nir_shader *low, struct kio *io, uint32_t *out, char *err,
                       size_t errsz)
{
   struct agx3c_bufs bufs = {0};
   bufs.args = io->args;
   bufs.nargs = k->nargs;
   bufs.buf[0] = io->x[0];
   bufs.words[0] = agx3c_k_in_words(k);
   bufs.buf[1] = out;
   bufs.words[1] = k->nout;
   for (unsigned s = 2; s < AGX3C_MAX_SLOTS; s++)
      if (io->x[s]) {
         bufs.buf[s] = io->x[s];
         bufs.words[s] = agx3c_k_xin_words(k);
      }
   struct agx3c_thread t;
   agx3c_k_grid(k, t.grid, t.local);
   for (t.wg[2] = 0; t.wg[2] < t.grid[2] / t.local[2]; t.wg[2]++)
      for (t.wg[1] = 0; t.wg[1] < t.grid[1] / t.local[1]; t.wg[1]++)
         for (t.wg[0] = 0; t.wg[0] < t.grid[0] / t.local[0]; t.wg[0]++)
            for (t.lid[2] = 0; t.lid[2] < t.local[2]; t.lid[2]++)
               for (t.lid[1] = 0; t.lid[1] < t.local[1]; t.lid[1]++)
                  for (t.lid[0] = 0; t.lid[0] < t.local[0]; t.lid[0]++) {
                     for (unsigned c = 0; c < 3; c++)
                        t.gid[c] = t.wg[c] * t.local[c] + t.lid[c];
                     bool ok;
                     switch (o) {
                     case O_EVAL_RAW: ok = agx3c_nir_eval_thread(raw, &bufs, &t, err, errsz); break;
                     case O_EVAL_LOW: ok = agx3c_nir_eval_thread(low, &bufs, &t, err, errsz); break;
                     case O_FOLD_RAW: ok = agx3c_nir_fold_lane(raw, &bufs, t.gid[0], err, errsz); break;
                     default: ok = agx3c_nir_fold_lane(low, &bufs, t.gid[0], err, errsz); break;
                     }
                     if (!ok)
                        return false;
                  }
   return true;
}

static int cmd_check(const struct agx3c_kernel *k, unsigned nseeds)
{
   nir_shader *raw = k->build();
   nir_shader *low = build_lowered(k, false);
   bool noeval = k->flags & AGX3C_K_NO_EVAL;
   unsigned noracle = noeval ? 0 : k->fold_ok ? 4 : 2;
   unsigned fails[4] = {0}, lanes_bad[4] = {0};
   unsigned long compared = 0, sentinel_words = 0;
   char err[256], first[4][512] = {{0}};
   struct kio io;
   kio_alloc(k, &io);
   uint32_t *exp = calloc(k->nout + 1, 4), *got = calloc(k->nout + 1, 4);
   unsigned nthreads = agx3c_k_threads(k);

   for (unsigned seed = 0; seed < nseeds; seed++) {
      agx3c_gen_inputs_k(k, seed, io.x);
      agx3c_gen_args(k, seed, io.args);
      agx3c_fill_out(k, exp);
      agx3c_run_ref_ka(k, io.x, io.args, exp);
      if (getenv("AGX3C_MUTATE_REF")) /* self test: a wrong reference must be caught */
         exp[3 % k->nout] ^= 1;
      for (unsigned i = 0; i < k->nout; i++)
         sentinel_words += exp[i] == AGX3C_SENTINEL;
      for (unsigned o = 0; o < noracle; o++) {
         agx3c_fill_out(k, got);
         err[0] = 0;
         bool ok = run_oracle(o, k, raw, low, &io, got, err, sizeof err);
         if (!ok) {
            fails[o]++;
            if (!first[o][0])
               snprintf(first[o], sizeof first[o], "seed %u: error: %s", seed, err);
            continue;
         }
         bool bad = false;
         for (unsigned i = 0; i < k->nout; i++) {
            compared++;
            if (got[i] != exp[i]) {
               lanes_bad[o]++;
               if (!bad && !first[o][0]) {
                  unsigned lane = i % nthreads;
                  snprintf(first[o], sizeof first[o],
                           "seed %u word %u (lane %u): ref %08x, %s %08x; in=%08x in2=%08x",
                           seed, i, lane, exp[i], oracle_name[o], got[i], io.x[0][lane % agx3c_k_in_words(k)],
                           io.x[2] ? io.x[2][lane % agx3c_k_xin_words(k)] : 0);
               }
               bad = true;
            }
         }
         if (bad)
            fails[o]++;
      }
   }
   int rc = 0;
   printf("%s: %u seeds x %u lanes, %lu words compared, %lu sentinel words kept by the reference\n",
          k->name, nseeds, nthreads, compared, sentinel_words);
   for (unsigned o = 0; o < noracle; o++) {
      if (fails[o] || lanes_bad[o]) {
         printf("  FAIL %-18s %u seeds fail, %u words differ; first: %s\n", oracle_name[o],
                fails[o], lanes_bad[o], first[o]);
         rc = 1;
      } else {
         printf("  PASS %-18s == C reference\n", oracle_name[o]);
      }
   }
   if (noeval)
      printf("  skip every NIR oracle (barrier / shared memory: the lane-by-lane evaluator cannot run it; the C reference and the interpreter apply)\n");
   else if (!k->fold_ok)
      printf("  skip fold oracles (control flow; the evaluator covers this kernel)\n");
   free(exp);
   free(got);
   kio_free(&io);
   ralloc_free(raw);
   ralloc_free(low);
   return rc;
}

static int cmd_nir(const struct agx3c_kernel *k)
{
   nir_shader *raw = k->build();
   printf("==== %s: %s\n---- as built (validated)\n", k->name, k->desc);
   nir_print_shader(raw, stdout);
   nir_shader *low = build_lowered(k, false);
   printf("---- after the stage-1 pipeline (validated after every pass)\n");
   nir_print_shader(low, stdout);
   ralloc_free(raw);
   ralloc_free(low);
   return 0;
}

/* ---- JSON dump (design 7.2 shape: cfg / inp / xin / expw / fk) -------------------------- */

static void put_words(FILE *f, const uint32_t *w, unsigned n)
{
   fputc('[', f);
   for (unsigned i = 0; i < n; i++)
      fprintf(f, "%s%u", i ? "," : "", w[i]);
   fputc(']', f);
}

static void print_to(const char *path, nir_shader *s)
{
   FILE *f = fopen(path, "w");
   if (!f) { perror(path); exit(1); }
   nir_print_shader(s, f);
   fclose(f);
}

static int cmd_json(const struct agx3c_kernel *k, const char *dir, unsigned nseeds)
{
   char path[1024];
   mkdir(dir, 0777);
   nir_shader *raw = k->build();
   nir_shader *low = build_lowered(k, false);
   snprintf(path, sizeof path, "%s/%s.raw.nir", dir, k->name);
   print_to(path, raw);
   snprintf(path, sizeof path, "%s/%s.nir", dir, k->name);
   print_to(path, low);

   snprintf(path, sizeof path, "%s/%s.json", dir, k->name);
   FILE *f = fopen(path, "w");
   if (!f) { perror(path); return 1; }
   unsigned grid[3], local[3];
   agx3c_k_grid(k, grid, local);
   fprintf(f, "{\n \"name\": \"%s\",\n \"formula\": \"%s\",\n \"fk\": %d,\n", k->name, k->desc, k->fk);
   fprintf(f, " \"grid\": [%u,%u,%u],\n \"local\": [%u,%u,%u],\n \"lanes\": %u,\n", grid[0] / local[0], grid[1] / local[1],
           grid[2] / local[2], local[0], local[1], local[2], agx3c_k_threads(k));
   fprintf(f, " \"nbuf\": %u,\n \"nin\": %u,\n \"nout\": %u,\n", k->nbuf, agx3c_k_in_words(k), k->nout);
   fprintf(f, " \"buffers\": [\n  {\"slot\":0,\"role\":\"in\",\"words\":%u},\n"
              "  {\"slot\":1,\"role\":\"out\",\"words\":%u,\"fill\":%u}", agx3c_k_in_words(k), k->nout,
           AGX3C_SENTINEL);
   for (unsigned s = 2; s < k->nbuf; s++)
      fprintf(f, ",\n  {\"slot\":%u,\"role\":\"in%u\",\"words\":%u}", s, s, agx3c_k_xin_words(k));
   fprintf(f, "\n ],\n \"seed_gen\": \"splitmix64, state = 0x5eed0000 + seed*0x1000193; in then in2%s; "
              "per word: 50%% uniform, 25%% special list, 25%% power of two +-1 "
              "(nir/agx3c_dump.c gen_word)\",\n", (k->nbuf > 3 || k->in_words || k->xin_words) ? " (then in3.. for more buffers)" : "");
   fprintf(f, " \"lowered_nir\": \"%s.nir\",\n \"seeds\": [\n", k->name);
   struct kio io;
   kio_alloc(k, &io);
   uint32_t *exp = calloc(k->nout + 1, 4);
   for (unsigned seed = 0; seed < nseeds; seed++) {
      agx3c_gen_inputs_k(k, seed, io.x);
      agx3c_gen_args(k, seed, io.args);
      agx3c_fill_out(k, exp);
      agx3c_run_ref_ka(k, io.x, io.args, exp);
      fprintf(f, "  {\"seed\":%u,\"inp\":", seed);
      put_words(f, io.x[0], agx3c_k_in_words(k));
      if (k->nbuf > 2) {
         fprintf(f, ",\"xin\":{");
         for (unsigned s = 2; s < k->nbuf; s++) {
            fprintf(f, "%s\"%u\":", s > 2 ? "," : "", s);
            put_words(f, io.x[s], agx3c_k_xin_words(k));
         }
         fputc('}', f);
      }
      fprintf(f, ",\"expw\":");
      put_words(f, exp, k->nout);
      fprintf(f, "}%s\n", seed + 1 < nseeds ? "," : "");
   }
   fprintf(f, " ]\n}\n");
   fclose(f);
   free(exp);
   kio_free(&io);
   ralloc_free(raw);
   ralloc_free(low);
   return 0;
}

/* ---- optional: GLSL compute -> SPIR-V -> NIR example (kernels/g01_mul.comp) --------------- */

nir_shader *agx3c_spirv_to_nir(const char *path);
static const char *g_spv;
static nir_shader *build_g01(void)
{
   nir_shader *s = agx3c_spirv_to_nir(g_spv);
   if (!s)
      exit(1);
   return s;
}
static void ref_g01(const struct agx3c_io *io, uint32_t i)
{
   io->out[i] = io->in[i] * 0x9e3779b1u + 0x811c9dc5u;
}
static const struct agx3c_kernel k_g01 = {"g01", "out[i] = in[i]*0x9e3779b1 + 0x811c9dc5 (GLSL)", AGX3C_LANES, 2, 0, 1, build_g01, ref_g01};

int main(int argc, char **argv)
{
   if (argc < 2) {
      fprintf(stderr, "usage: %s list | nir [k|all] | check [k|all] [--seeds N] | json [k|all] --out DIR [--seeds N]\n", argv[0]);
      return 2;
   }
   const char *cmd = argv[1], *which = "all", *out = NULL;
   unsigned seeds = 0;
   for (int i = 2; i < argc; i++) {
      if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
      else if (!strcmp(argv[i], "--seeds") && i + 1 < argc) seeds = atoi(argv[++i]);
      else which = argv[i];
   }
   glsl_type_singleton_init_or_ref();

   if (!strcmp(cmd, "list")) {
      for (unsigned i = 0; i < agx3c_kernel_count; i++)
         printf("%s  %s\n", agx3c_kernel_table[i]->name, agx3c_kernel_table[i]->desc);
      return 0;
   }
   int rc = 0;
   if (!strcmp(cmd, "glsl")) { /* agx3c_dump glsl FILE.spv [--seeds N] */
      if (!getenv("AGX3C_SPV")) { fprintf(stderr, "glsl: pass the .spv path in AGX3C_SPV\n"); return 2; }
      g_spv = getenv("AGX3C_SPV");
      cmd_nir(&k_g01);
      return cmd_check(&k_g01, seeds ? seeds : NSEEDS_DEFAULT);
   }
   for (unsigned i = 0; i < agx3c_kernel_count; i++) {
      const struct agx3c_kernel *k = agx3c_kernel_table[i];
      if (strcmp(which, "all") && strcmp(which, k->name))
         continue;
      if (!strcmp(cmd, "nir")) rc |= cmd_nir(k);
      else if (!strcmp(cmd, "check")) rc |= cmd_check(k, seeds ? seeds : NSEEDS_DEFAULT);
      else if (!strcmp(cmd, "json")) {
         if (!out) { fprintf(stderr, "json needs --out DIR\n"); return 2; }
         rc |= cmd_json(k, out, seeds ? seeds : JSON_SEEDS_DEFAULT);
      } else { fprintf(stderr, "unknown command %s\n", cmd); return 2; }
   }
   if (strcmp(which, "all") && !find(which)) { fprintf(stderr, "no kernel %s\n", which); return 2; }
   return rc;
}
