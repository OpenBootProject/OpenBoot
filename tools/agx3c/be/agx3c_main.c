// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c: kernel name -> .agx3s listing + .json (design D6), and small modes for the unit tests.
 *
 *   agx3c list
 *   agx3c compile <kNN|all> [--out DIR] [--seeds N] [--print]
 *   agx3c passes FILE [--lastuse|--waits]   read a listing (register numbers = virtual registers
 *                                           with all flag words at their base values), run the
 *                                           passes, print the result; exit 1 on a validator error
 *   agx3c validate FILE [--waits]           validate the modifiers (and waits) of a listing as written
 *   agx3c ra FILE                           S4 allocation of a listing (virtual registers = register numbers; --ra-policy=trivial: the S1 one)
 *   agx3c ra-validate FILE                  validate an allocation written as v7@R3 (or plain registers)
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "nir.h"
#include "nir_builder.h"
#include "agx3c_kernels.h"
#include "agx3_ir.h"
#include "agx3_extra.h"

/* ---- inputs: kernels/agx3c_io.c (the generator of nir/agx3c_dump.c; a test checks seed 0..N against the S0 dump) ---- */
static void put_words(FILE *f, const uint32_t *w, unsigned n)
{
   fputc('[', f);
   for (unsigned i = 0; i < n; i++)
      fprintf(f, "%s%u", i ? "," : "", w[i]);
   fputc(']', f);
}

struct kio {
   uint32_t *x[AGX3C_MAX_SLOTS];
   uint32_t *exp;
   uint32_t args[16];
};

static void kio_alloc(const struct agx3c_kernel *k, unsigned nbuf, struct kio *io)
{
   memset(io, 0, sizeof *io);
   unsigned nb = nbuf < 3 ? 3 : nbuf;
   io->x[0] = calloc(agx3c_k_in_words(k), 4);
   for (unsigned s = 2; s < nb; s++)
      io->x[s] = calloc(agx3c_k_xin_words(k), 4);
   io->exp = calloc(k->nout + 1, 4);
}

static void kio_free(struct kio *io)
{
   for (unsigned s = 0; s < AGX3C_MAX_SLOTS; s++)
      free(io->x[s]);
   free(io->exp);
}

static void kio_gen(const struct agx3c_kernel *k, unsigned seed, struct kio *io)
{
   agx3c_gen_inputs_k(k, seed, io->x);
   agx3c_gen_args(k, seed, io->args);
   agx3c_fill_out(k, io->exp);
   agx3c_run_ref_ka(k, io->x, io->args, io->exp);
}

static void put_xin(FILE *f, const struct agx3c_kernel *k, unsigned nbuf, struct kio *io)
{
   fputc('{', f);
   for (unsigned s = 2; s < nbuf; s++) {
      fprintf(f, "%s\"%u\":", s > 2 ? "," : "", s);
      put_words(f, io->x[s], agx3c_k_xin_words(k));
   }
   fputc('}', f);
}

/* S6: the raw pointer-table slots of an argument kernel: slot first + q = args[2q] | args[2q+1] << 32 (U(2k) = low word, U(2k+1) = high word) */
static void put_args(FILE *f, const struct agx3_shader_info *info, const struct kio *io)
{
   if (!info->arg_words)
      return;
   fprintf(f, ",\"args\":");
   put_words(f, io->args, info->arg_words);
   fprintf(f, ",\"raw\":{");
   for (unsigned q = 0; q < (info->arg_words + 1) / 2; q++)
      fprintf(f, "%s\"%u\":%" PRIu64, q ? "," : "", info->arg_first_slot + q, (uint64_t)io->args[2 * q] | (uint64_t)io->args[2 * q + 1] << 32);
   fputc('}', f);
}

static void put_seed(FILE *f, const struct agx3c_kernel *k, const struct agx3_shader_info *info, unsigned nbuf, unsigned seed)
{
   struct kio io;
   kio_alloc(k, nbuf, &io);
   kio_gen(k, seed, &io);
   fprintf(f, "{\"seed\":%u,\"inp\":", seed);
   put_words(f, io.x[0], agx3c_k_in_words(k));
   if (nbuf > 2) {
      fprintf(f, ",\"xin\":");
      put_xin(f, k, nbuf, &io);
   }
   put_args(f, info, &io);
   fprintf(f, ",\"expw\":");
   put_words(f, io.exp, k->nout);
   fputc('}', f);
   kio_free(&io);
}

/* kernel-table pointer-table offsets of the extra buffers (g3_buf8: the same slot_off) */
static const unsigned slot_off[AGX3C_MAX_SLOTS] = {0, 0, 24576, 32768, 40960, 49152, 57344, 65536};

void agx3c_write_json(const char *path, const struct agx3c_kernel *k, const struct agx3_shader_info *info,
                       unsigned nseeds)
{
   FILE *f = fopen(path, "w");
   if (!f) {
      perror(path);
      exit(1);
   }
   unsigned grid[3], local[3], nbuf = info->nbuf;
   unsigned nbuf_all = nbuf;
   if (info->arg_words)                      /* S6: the raw argument slots are no buffers */
      nbuf = info->arg_first_slot;
   agx3c_k_grid(k, grid, local);
   unsigned lanes = agx3c_k_threads(k);
   /* a kernel with the S0 geometry and at most three buffers gets exactly the S1..S4 json (the hand-over files k1, k2, k1-ra, k2-ra stay current) */
   bool ext = k->ninit || info->arg_words || info->frame_words || k->nargs || k->tgmem || info->tgmem_bytes || info->uses_barrier || nbuf > 3 || k->flags || k->notes || k->in_words || k->xin_words ||
              grid[0] != 64 || grid[1] != 1 || grid[2] != 1 || local[0] != 64 || local[1] != 1 || local[2] != 1;
   fprintf(f, "{\n \"name\": \"%s\",\n \"formula\": \"%s\",\n \"fk\": %d,\n", k->name, k->desc, k->fk);
   fprintf(f, " \"stage\": \"agx3c S1\",\n \"layout\": \"ktab\",\n \"listing\": \"%s.agx3s\",\n", k->name);
   fprintf(f, " \"bytes\": null,\n \"bytes_note\": \"none: no encoder output exists yet; nothing here has run on hardware\",\n");
   fprintf(f, " \"groups\": [%u,%u,%u],\n \"local\": [%u,%u,%u],\n \"lanes\": %u,\n", grid[0] / local[0], grid[1] / local[1],
           grid[2] / local[2], local[0], local[1], local[2], lanes);
   fprintf(f, " \"info\": {\"nbuf\": %u, \"args_slot\": null, \"frame_words\": %u, \"tgmem_bytes\": %u, "
              "\"uses_barrier\": %s, \"num_gprs\": %u, \"ninstr\": %u, \"main_offset\": 0, "
              "\"uniform_args\": 0, \"code_len\": null, \"code_len_note\": \"unknown until the encoder exists\"},\n",
           info->nbuf, info->frame_words, info->tgmem_bytes, info->uses_barrier ? "true" : "false", info->num_gprs, info->ninstr);
   if (!ext)
      ;
   else if (k->flags & AGX3C_K_GRID_UNPROVEN)
      fprintf(f, " \"grid_shape_hardware_proven\": false,\n \"grid_shape_note\": \"grid shape not hardware-proven: no hardware-passed kernel dispatched this many rows / groups "
                 "with a pool large enough (ISA reference 1.5, 3.6); the compiler output does not depend on the shape\",\n");
   else
      fprintf(f, " \"grid_shape_hardware_proven\": true,\n");
   if (k->notes)
      fprintf(f, " \"notes\": \"%s\",\n", k->notes);
   /* the shape of the kernel-table entry (gen_ktab_ext cfg; grid is in threads) */
   fprintf(f, " \"cfg\": {\"grid\": [%u,%u,%u], \"local\": [%u,%u,%u], \"tgmem\": %u, \"w0\": 0, \"nbuf\": %u, "
              "\"tgslot\": 0, \"nin\": %u, \"nout\": %u, \"init\": [",
           grid[0], grid[1], grid[2], local[0], local[1], local[2], info->tgmem_bytes, nbuf_all, agx3c_k_in_words(k), k->nout);
   for (unsigned i = 0; i < k->ninit; i++)
      fprintf(f, "%s%u", i ? "," : "", k->init[i]);
   fprintf(f, "], \"slot_off\": {");
   for (unsigned s = 2; s < nbuf && s < AGX3C_MAX_SLOTS; s++)
      fprintf(f, "%s\"%u\": %u", s > 2 ? ", " : "", s, slot_off[s]);
   fprintf(f, "}");
   /* S6: the new fields of struct agx3_ktab_cfg of the ktabx branch (frame, rawmask; the raw values are per seed) */
   if (info->frame_words)
      fprintf(f, ", \"frame\": %u", info->frame_words);
   if (info->rawmask)
      fprintf(f, ", \"rawmask\": %u", info->rawmask);
   fprintf(f, "},\n");
   if (info->arg_words || info->frame_words || info->nspill_webs)
      fprintf(f, " \"s6\": {\"frame_words\": %u, \"spilled_values\": %u, \"stack_stores\": %u, \"stack_reloads\": %u, \"stack_words_used\": %u, \"arg_words\": %u, "
                 "\"arg_first_slot\": %u, \"rawmask\": %u, \"args_uniform_source\": %s, \"ra_limit\": %u},\n",
              info->frame_words, info->nspill_webs, info->nspill_stores, info->nspill_reloads, info->nslot_words, info->arg_words, info->arg_first_slot, info->rawmask,
              info->args_uniform_src ? "true" : "false", agx3_opts.ra_limit);
   if (info->args_uniform_src)
      fprintf(f, " \"shape_hardware_proven\": false,\n \"shape_note\": \"shape not hardware-proven: a uniform register as a SOURCE operand of op11082 / op11756 "
                 "(the form of ktabx kernel 224, which has not run on hardware either)\",\n");
   else if (info->arg_words)
      fprintf(f, " \"shape_hardware_proven\": false,\n \"shape_note\": \"shape not hardware-proven: the argument words are moved into registers by op606 Rd, #0, U<n>/4, #0 "
                 "(the form of Apple's own preamble code; no kernel-table kernel has it) and the raw pointer-table slots themselves are the unrun ktabx feature\",\n");
   if (ext)
      fprintf(f, " \"buffers\": [\n  {\"slot\":0,\"role\":\"in\",\"words\":%u},\n"
                 "  {\"slot\":1,\"role\":\"out\",\"words\":%u,\"fill\":%u,\"init_words\":%u}", agx3c_k_in_words(k), k->nout, AGX3C_SENTINEL, k->ninit);
   else
      fprintf(f, " \"buffers\": [\n  {\"slot\":0,\"role\":\"in\",\"words\":%u},\n"
                 "  {\"slot\":1,\"role\":\"out\",\"words\":%u,\"fill\":%u}", agx3c_k_in_words(k), k->nout, AGX3C_SENTINEL);
   for (unsigned s = 2; s < nbuf; s++)
      fprintf(f, ",\n  {\"slot\":%u,\"role\":\"in%u\",\"words\":%u}", s, s == 2 ? 2 : s, agx3c_k_xin_words(k));
   fprintf(f, "\n ],\n \"seed_gen\": \"splitmix64, state = 0x5eed0000 + seed*0x1000193; in then in2%s; per word: 50%% uniform, "
              "25%% special list, 25%% power of two +-1 (the generator of nir/agx3c_dump.c)\",\n", ext ? " (then in3.. for more buffers)" : "");
   /* seed 0 in the field names of a kernel-table entry (gen_ktab_ext: inp / xin / expw), for a hardware run with one input set */
   {
      struct kio io;
      kio_alloc(k, nbuf, &io);
      kio_gen(k, 0, &io);
      fprintf(f, " \"inp\": ");
      put_words(f, io.x[0], agx3c_k_in_words(k));
      if (nbuf > 2) {
         fprintf(f, ",\n \"xin\": ");
         put_xin(f, k, nbuf, &io);
      }
      put_args(f, info, &io);       /* ,"args": [...], "raw": {...} for seed 0 (the kernel-table entry's raw[]) */
      fprintf(f, ",\n \"expw\": ");
      put_words(f, io.exp, k->nout);
      fprintf(f, ",\n");
      kio_free(&io);
   }
   fprintf(f, " \"seeds\": [\n");
   for (unsigned s = 0; s < nseeds; s++) {
      fputs("  ", f);
      put_seed(f, k, info, nbuf, s);
      fprintf(f, "%s\n", s + 1 < nseeds ? "," : "");
   }
   fprintf(f, " ]\n}\n");
   fclose(f);
}

int agx3c_frag_main(int argc, char **argv);
int agx3c_vert_main(int argc, char **argv);

static char *slurp(const char *path)
{
   FILE *f = fopen(path, "rb");
   if (!f) {
      fprintf(stderr, "%s: %s\n", path, strerror(errno));
      exit(2);
   }
   fseek(f, 0, SEEK_END);
   long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   char *b = malloc(n + 1);
   if (fread(b, 1, n, f) != (size_t)n)
      exit(2);
   b[n] = 0;
   fclose(f);
   return b;
}

static int cmd_compile(const struct agx3c_kernel *k, const char *out, unsigned nseeds, bool print)
{
   unsigned grid[3], local[3];
   agx3c_k_grid(k, grid, local);
   for (unsigned q = 0; q < 3; q++)
      agx3_opts.grid[q] = grid[q];
   nir_shader *s = k->build();
   if (!agx3c_run_pipeline(s, false)) {
      fprintf(stderr, "%s: NIR pipeline failed\n", k->name);
      return 1;
   }
   struct agx3_func fn;
   struct agx3_shader_info info;
   char err[512];
   agx3_func_init(&fn);
   unsigned saved_limit = agx3_opts.ra_limit;
   bool saved_usrc = agx3_opts.args_uniform_src;
   if (!agx3_opts.ra_limit)                          /* S6: the register limit of a spill kernel (a command-line --ra-limit wins) */
      agx3_opts.ra_limit = k->ra_limit;
   if (k->flags & AGX3C_K_ARGS_USRC)
      agx3_opts.args_uniform_src = true;
   bool compiled = agx3_compile_shader(s, &fn, &info, err, sizeof err);
   if (!compiled) {
      agx3_opts.ra_limit = saved_limit;
      agx3_opts.args_uniform_src = saved_usrc;
   }
   if (!compiled) {
      fprintf(stderr, "%s: error: %s\n", k->name, err);
      agx3_func_free(&fn);
      ralloc_free(s);
      return 1;
   }
   char hdr[2048];
   const char *stage = agx3_func_has_cf(&fn) ? "S2" : "S1";
   bool dflt = grid[0] == 64 && grid[1] == 1 && grid[2] == 1 && local[0] == 64 && local[1] == 1 && local[2] == 1 && info.nbuf <= 3 && !info.tgmem_bytes;
   char geom[256];
   if (dflt)
      snprintf(geom, sizeof geom, "%u thread group of 64", 1);
   else
      snprintf(geom, sizeof geom, "dispatch %u x %u x %u threads, groups of %u x %u x %u", grid[0], grid[1], grid[2], local[0], local[1], local[2]);
   snprintf(hdr, sizeof hdr,
            "; agx3c %s %s: %s\n"
            "; layout ktab (main only); buffers: slot 0 = in, slot 1 = out%s; %s\n"
            "; info: nbuf=%u frame_words=%u tgmem_bytes=%u num_gprs=%u ninstr=%u code_len=unknown\n"
            "; nothing in this listing has run on hardware; the end instruction may need a 2-byte nop in front of it (4-byte alignment) once bytes exist\n%s%s",
            stage, k->name, k->desc, info.nbuf > 3 ? ", slots 2.. = more inputs" : info.nbuf > 2 ? ", slot 2 = in2" : "", geom, info.nbuf, info.frame_words,
            info.tgmem_bytes, info.num_gprs, info.ninstr,
            (k->flags & AGX3C_K_GRID_UNPROVEN) ? "; grid shape not hardware-proven (no hardware-passed kernel dispatched this many rows / groups with a sufficient pool)\n" : "",
            agx3_opts.allow_unproven ? "; UNPROVEN: compiled with --unproven, so control-flow shapes without hardware precedent (E4/E5/E6) may be present: interpreter experiments only\n" : "");
   if (print)
      agx3_print_func(stdout, &fn, hdr);
   if (out) {
      char path[1024];
      mkdir(out, 0777);
      snprintf(path, sizeof path, "%s/%s.agx3s", out, k->name);
      FILE *f = fopen(path, "w");
      if (!f) {
         perror(path);
         return 1;
      }
      agx3_print_func(f, &fn, hdr);
      fclose(f);
      snprintf(path, sizeof path, "%s/%s.json", out, k->name);
      agx3c_write_json(path, k, &info, nseeds);
   }
   printf("%s: ok, %u instructions, %u registers%s\n", k->name, info.ninstr, info.num_gprs, "");
   if (info.frame_words || info.arg_words)
      printf("%s: S6 frame_words=%u spilled_values=%u stores=%u reloads=%u stack_words=%u arg_words=%u raw_slots=%u..%u\n", k->name, info.frame_words, info.nspill_webs,
             info.nspill_stores, info.nspill_reloads, info.nslot_words, info.arg_words, info.arg_words ? info.arg_first_slot : 0,
             info.arg_words ? info.arg_first_slot + (info.arg_words + 1) / 2 - 1 : 0);
   agx3_opts.ra_limit = saved_limit;
   agx3_opts.args_uniform_src = saved_usrc;
   agx3_func_free(&fn);
   ralloc_free(s);
   return 0;
}

/* extra kernels: compile only (no S0 reference); `extra list`, `extra NAME [--out DIR] [--print]` */
static int cmd_extra(const struct agx3_extra *table, const char *name, const char *out, bool print)
{
   for (const struct agx3_extra *x = table; x->name; x++) {
      if (strcmp(name, x->name))
         continue;
      nir_shader *s = x->build();
      if (!agx3c_run_pipeline(s, false)) {
         fprintf(stderr, "%s: NIR pipeline failed\n", x->name);
         return 1;
      }
      struct agx3_func fn;
      struct agx3_shader_info info;
      char err[512];
      agx3_func_init(&fn);
      if (!agx3_compile_shader(s, &fn, &info, err, sizeof err)) {
         fprintf(stderr, "%s: error: %s\n", x->name, err);
         return 1;
      }
      if (print)
         agx3_print_func(stdout, &fn, NULL);
      if (out) {
         char path[1024];
         mkdir(out, 0777);
         snprintf(path, sizeof path, "%s/%s.agx3s", out, x->name);
         FILE *f = fopen(path, "w");
         if (!f) {
            perror(path);
            return 1;
         }
         fprintf(f, "; agx3c %s extra kernel %s: %s (nbuf=%u nout=%u)\n%s", agx3_func_has_cf(&fn) ? "S2" : "S1", x->name, x->desc, info.nbuf,
                 x->nout, agx3_opts.allow_unproven ? "; UNPROVEN: compiled with --unproven (shapes without hardware precedent may be present)\n" : "");
         agx3_print_func(f, &fn, NULL);
         fclose(f);
      }
      printf("%s: ok, %u instructions, %u registers\n", x->name, info.ninstr, info.num_gprs);
      agx3_func_free(&fn);
      ralloc_free(s);
      return 0;
   }
   fprintf(stderr, "no extra kernel %s\n", name);
   return 2;
}

static int cmd_listing(const char *mode, const char *file, bool waits_flag, bool lastuse_only, bool waits_only)
{
   struct agx3_func fn;
   char err[512];
   agx3_func_init(&fn);
   char *text = slurp(file);
   if (!agx3_parse_listing(text, &fn, err, sizeof err)) {
      fprintf(stderr, "parse error: %s\n", err);
      return 2;
   }
   free(text);
   int rc = 0;
   if (agx3_func_has_cf(&fn) && strcmp(mode, "ra") && strcmp(mode, "ra-validate") && strcmp(mode, "spill-validate") && !agx3_validate_cf(&fn, err, sizeof err)) {
      fprintf(stderr, "invalid: %s\n", err);
      agx3_func_free(&fn);
      return 1;
   }
   if (!strcmp(mode, "validate")) {
      agx3_opts.listing_mode = true;
      if (!agx3_validate_lastuse(&fn, err, sizeof err)) {
         fprintf(stderr, "invalid: %s\n", err);
         rc = 1;
      } else if (waits_flag && !agx3_validate_waits(&fn, err, sizeof err)) {
         fprintf(stderr, "invalid: %s\n", err);
         rc = 1;
      } else
         printf("valid\n");
   } else if (!strcmp(mode, "ra")) {
      if (!agx3_ra(&fn, err, sizeof err)) {      /* S4: the policy switches apply (--ra-policy=trivial gives the S1 allocation) */
         fprintf(stderr, "error: %s\n", err);
         rc = 1;
      } else if (!agx3_validate_ra(&fn, err, sizeof err)) {
         fprintf(stderr, "invalid: %s\n", err);
         rc = 1;
      } else {
         printf("; ra: %u registers, %u phi copies removed, pressure %u\n", fn.num_gprs, fn.ra_copies_removed, fn.ra_pressure);
         agx3_print_func(stdout, &fn, NULL);
      }
   } else if (!strcmp(mode, "spill-validate")) {   /* S6: the stack discipline of a listing (`frame N` directive, `; web N` comments) */
      if (!agx3_validate_spill(&fn, err, sizeof err)) {
         fprintf(stderr, "invalid: %s\n", err);
         rc = 1;
      } else
         printf("valid\n");
   } else if (!strcmp(mode, "ra-validate")) {   /* the allocation as written (v7@R3 syntax, or plain registers) */
      if (!agx3_validate_ra(&fn, err, sizeof err)) {
         fprintf(stderr, "invalid: %s\n", err);
         rc = 1;
      } else
         printf("valid\n");
   } else {
      if (!waits_only)
         agx3_lastuse(&fn);
      if (!lastuse_only && !agx3_waits(&fn, err, sizeof err)) {
         fprintf(stderr, "error: %s\n", err);
         rc = 1;
      } else if (!agx3_validate_lastuse(&fn, err, sizeof err)) {
         fprintf(stderr, "invalid: %s\n", err);
         rc = 1;
      } else if (!lastuse_only && !agx3_validate_waits(&fn, err, sizeof err)) {
         fprintf(stderr, "invalid: %s\n", err);
         rc = 1;
      } else
         agx3_print_func(stdout, &fn, NULL);
   }
   agx3_func_free(&fn);
   return rc;
}

int main(int argc, char **argv)
{
   /* global switches (removed from argv before the commands look at it) */
   for (int i = 1; i < argc;) {
      int drop = 1;
      if (!strcmp(argv[i], "--unproven"))
         agx3_opts.allow_unproven = true;
      else if (!strncmp(argv[i], "--precedent=", 12)) {      /* strict (default): forms with exact hardware precedent where the compiler can choose; off: the S1..S7 behaviour */
         if (!strcmp(argv[i] + 12, "strict"))
            agx3_opts.precedent_off = agx3_opts.precedent_replay = false;
         else if (!strcmp(argv[i] + 12, "replay")) {
            agx3_opts.precedent_off = false;
            agx3_opts.precedent_replay = true;
         }
         else if (!strcmp(argv[i] + 12, "off"))
            agx3_opts.precedent_off = true, agx3_opts.precedent_replay = false;
         else {
            fprintf(stderr, "unknown --precedent=%s (strict | replay | off)\n", argv[i] + 12);
            return 2;
         }
      } else if (!strcmp(argv[i], "--test-skip-validate"))
         agx3_opts.test_skip_validate = true;
      else if (!strcmp(argv[i], "--test-bad-drop"))
         agx3_opts.test_bad_drop = 1;
      else if (!strncmp(argv[i], "--ra-policy=", 12)) {      /* S4: compact (default) | corpus | trivial (the S1/S2 allocation, the baseline) */
         const char *p = argv[i] + 12;
         if (!strcmp(p, "compact"))
            agx3_opts.ra_policy = AGX3_RA_COMPACT;
         else if (!strcmp(p, "corpus"))
            agx3_opts.ra_policy = AGX3_RA_CORPUS;
         else if (!strcmp(p, "trivial"))
            agx3_opts.ra_policy = AGX3_RA_TRIVIAL;
         else {
            fprintf(stderr, "unknown --ra-policy=%s (compact | corpus | trivial)\n", p);
            return 2;
         }
      } else if (!strcmp(argv[i], "--ra-no-coalesce"))
         agx3_opts.ra_no_coalesce = true;
      else if (!strcmp(argv[i], "--test-bad-spill"))
         agx3_opts.test_bad_spill = 1;
      else if (!strcmp(argv[i], "--test-bad-frame"))
         agx3_opts.test_bad_spill = 2;
      else if (!strcmp(argv[i], "--test-no-forward"))
         agx3_opts.test_no_forward = true;
      else if (!strncmp(argv[i], "--stack-gap=", 12))
         agx3_opts.st_ld_gap = (unsigned)strtoul(argv[i] + 12, NULL, 10);
      else if (!strcmp(argv[i], "--no-spill"))
         agx3_opts.no_spill = true;
      else if (!strcmp(argv[i], "--args-uniform-src"))
         agx3_opts.args_uniform_src = true;
      else if (!strncmp(argv[i], "--peephole=", 11) || !strncmp(argv[i], "--peephole-unproven=", 20)) {   /* S7: cmp,imm | all (shapes with precedent); unproven: imm,mod */
         bool unp = argv[i][10] == '-';
         unsigned *dst = unp ? &agx3_opts.peep_unproven : &agx3_opts.peep;
         char *list = strdup(argv[i] + (unp ? 20 : 11));
         for (char *tok = strtok(list, ","); tok; tok = strtok(NULL, ",")) {
            if (!strcmp(tok, "cmp") && !unp)
               *dst |= PEEP_CMP;
            else if (!strcmp(tok, "skip") && !unp)
               *dst |= PEEP_SKIP;
            else if (!strcmp(tok, "cse") && !unp)
               *dst |= PEEP_CSE;
            else if (!strcmp(tok, "imm"))
               *dst |= PEEP_IMM;
            else if (!strcmp(tok, "mod") && unp)
               *dst |= PEEP_MOD;
            else if (!strcmp(tok, "all") && !unp)
               *dst |= PEEP_CMP | PEEP_IMM | PEEP_CSE;
            else if (!strcmp(tok, "all") && unp)
               *dst |= PEEP_IMM | PEEP_MOD;
            else if (strcmp(tok, "none")) {
               fprintf(stderr, "unknown peephole '%s' (with precedent: cmp imm all; unproven: imm mod all; none)\n", tok);
               return 2;
            }
         }
         free(list);
      } else if (!strcmp(argv[i], "--test-bad-ra"))
         agx3_opts.test_bad_ra = 1;
      else if (!strncmp(argv[i], "--ra-limit=", 11))
         agx3_opts.ra_limit = (unsigned)atoi(argv[i] + 11);
      else
         drop = 0;
      if (drop) {
         for (int j = i; j + 1 < argc; j++)
            argv[j] = argv[j + 1];
         argc--;
      } else
         i++;
   }
   if (argc < 2) {
      fprintf(stderr, "usage: %s list | compile <kNN|all> [--out DIR] [--seeds N] [--print] | passes FILE [--lastuse|--waits] | "
                      "validate FILE [--waits] | ra FILE | ra-validate FILE   (switches: --ra-policy=compact|corpus|trivial --ra-no-coalesce)\n", argv[0]);
      return 2;
   }
   const char *cmd = argv[1];
   if (!strcmp(cmd, "passes") || !strcmp(cmd, "validate") || !strcmp(cmd, "ra") || !strcmp(cmd, "ra-validate") || !strcmp(cmd, "spill-validate")) {
      if (argc < 3)
         return 2;
      bool w = false, lu = false, wo = false;
      for (int i = 3; i < argc; i++) {
         if (!strcmp(argv[i], "--waits")) {
            w = true;
            wo = true;
         } else if (!strcmp(argv[i], "--lastuse"))
            lu = true;
      }
      return cmd_listing(cmd, argv[2], w, lu, wo);
   }
   if (!strcmp(cmd, "fragment")) {       /* s1a: be/agx3c_frag.c */
      glsl_type_singleton_init_or_ref();
      return agx3c_frag_main(argc, argv);
   }
   if (!strcmp(cmd, "vertex")) {         /* s2a: be/agx3c_frag.c */
      glsl_type_singleton_init_or_ref();
      return agx3c_vert_main(argc, argv);
   }
   if (!strcmp(cmd, "s4") || !strcmp(cmd, "fuzz") || !strcmp(cmd, "fuzz5") || !strcmp(cmd, "fuzz7") || !strcmp(cmd, "fuzz8") || !strcmp(cmd, "glsl"))
      return agx3c_s4_main(argc, argv);
   if (!strcmp(cmd, "unsupported") || !strcmp(cmd, "unsupported-cf") || !strcmp(cmd, "unsupported-s5") || !strcmp(cmd, "unsupported-s6")) { /* one line per case: name | expected | actual message (or "COMPILED") */
      glsl_type_singleton_init_or_ref();
      for (const struct agx3_extra *x = !strcmp(cmd, "unsupported") ? agx3_unsupported : !strcmp(cmd, "unsupported-cf") ? agx3_unsupported_cf : !strcmp(cmd, "unsupported-s6") ? agx3_unsupported_s6 : agx3_unsupported_s5; x->name; x++) {
         nir_shader *s = x->build();
         struct agx3_func fn;
         struct agx3_shader_info info;
         char err[512];
         if (!agx3c_run_pipeline(s, false))
            snprintf(err, sizeof err, "PIPELINE FAILED");
         else {
            agx3_func_init(&fn);
            if (agx3_compile_shader(s, &fn, &info, err, sizeof err))
               snprintf(err, sizeof err, "COMPILED");
            agx3_func_free(&fn);
         }
         printf("%s | %s | %s\n", x->name, x->desc, err);
         ralloc_free(s);
      }
      return 0;
   }
   if (!strcmp(cmd, "extra") || !strcmp(cmd, "extra-cf")) {
      const struct agx3_extra *table = !strcmp(cmd, "extra") ? agx3_extras : agx3_extras_cf;
      glsl_type_singleton_init_or_ref();
      const char *name = argc > 2 ? argv[2] : "list", *out = NULL;
      bool print = false;
      for (int i = 3; i < argc; i++) {
         if (!strcmp(argv[i], "--out") && i + 1 < argc)
            out = argv[++i];
         else if (!strcmp(argv[i], "--print"))
            print = true;
      }
      if (!strcmp(name, "list")) {
         for (const struct agx3_extra *x = table; x->name; x++)
            printf("%s %u %u %s\n", x->name, x->nout, x->nbuf, x->desc);
         return 0;
      }
      int rc = cmd_extra(table, name, out, print);
      if (rc == 2 && table == agx3_extras_cf)       /* the refusal kernels can be compiled with --unproven to see what the design would emit */
         rc = cmd_extra(agx3_unsupported_cf, name, out, print);
      return rc;
   }
   const char *which = "all", *out = NULL;
   unsigned seeds = 4;
   bool print = false;
   for (int i = 2; i < argc; i++) {
      if (!strcmp(argv[i], "--out") && i + 1 < argc)
         out = argv[++i];
      else if (!strcmp(argv[i], "--seeds") && i + 1 < argc)
         seeds = atoi(argv[++i]);
      else if (!strcmp(argv[i], "--print"))
         print = true;
      else
         which = argv[i];
   }
   glsl_type_singleton_init_or_ref();
   if (!strcmp(cmd, "list")) {
      for (unsigned i = 0; i < agx3c_kernel_count; i++)
         printf("%s  %s\n", agx3c_kernel_table[i]->name, agx3c_kernel_table[i]->desc);
      return 0;
   }
   if (strcmp(cmd, "compile")) {
      fprintf(stderr, "unknown command %s\n", cmd);
      return 2;
   }
   int rc = 0, found = 0;
   for (unsigned i = 0; i < agx3c_kernel_count; i++) {
      const struct agx3c_kernel *k = agx3c_kernel_table[i];
      if (strcmp(which, "all") && strcmp(which, k->name))
         continue;
      found = 1;
      rc |= cmd_compile(k, out, seeds, print);
   }
   if (!found) {
      fprintf(stderr, "no kernel %s\n", which);
      return 2;
   }
   return rc;
}
