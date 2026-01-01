// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3c S0: test kernel interface (design D2/D6).
 *
 * Buffer slots: 0 = in (AGX3C_IN_WORDS words), 1 = out (nout words, pre-filled with the
 * 0xdeadbeef sentinel), 2 = in2 (AGX3C_IN2_WORDS words, only some kernels).
 * Grid: 1 workgroup of 64 threads; the per-thread id is global_invocation_id.x.
 */
#ifndef AGX3C_KERNELS_H
#define AGX3C_KERNELS_H

#include <stdint.h>
#include "nir.h"

#define AGX3C_LANES 64
#define AGX3C_IN_WORDS 72  /* 64 lanes + 8 pad words: k07 reads in[i+1] */
#define AGX3C_IN2_WORDS 64
#define AGX3C_SENTINEL 0xdeadbeefu

struct agx3c_io {
   const uint32_t *in;   /* slot 0 */
   const uint32_t *in2;  /* slot 2 */
   uint32_t *out;        /* slot 1 */
   /* S5: every input buffer by slot (x[0] = in, x[2] = in2, x[3]..x[7] more inputs; x[1] is the out buffer), and the thread of this call */
   const uint32_t *x[8];
   uint32_t gid[3], lid[3], wg[3];  /* global / local invocation id, workgroup id */
   uint32_t grid[3], local[3];      /* dispatch size in threads, workgroup size in threads */
   uint32_t args[16];               /* S6: kernel arguments (32-bit words, load_push_constant at byte offset 4 * j) */
};

typedef void (*agx3c_ref_fn)(const struct agx3c_io *io, uint32_t gid);
/* S5: a kernel with a barrier or shared memory has a whole-dispatch reference instead (the per-thread one is NULL) */
typedef void (*agx3c_ref_all_fn)(const struct agx3c_io *io);

/* kernel flags */
#define AGX3C_K_NO_EVAL 1        /* the lane-by-lane NIR evaluator cannot run it (barrier, shared memory): only the C reference applies */
#define AGX3C_K_ARGS_USRC 4      /* S6: compile with the uniform-source operand form of the arguments (--args-uniform-src; shape not hardware-proven) */
#define AGX3C_K_GRID_UNPROVEN 2  /* the dispatch shape has no hardware-passed kernel with this many rows / groups (reference 1.5: pool size) */

struct agx3c_kernel {
   const char *name;     /* "k01" */
   const char *desc;     /* the formula, for dumps */
   unsigned nout;        /* words in slot 1 */
   unsigned nbuf;        /* highest slot + 1 */
   int fk;               /* 0 = exact compare, 1 = 1 ulp allowed on the hardware */
   int fold_ok;          /* straight-line: the NIR constant-folding oracle applies */
   nir_shader *(*build)(void);
   agx3c_ref_fn ref;
   /* S5 (all zero = the S0 defaults: 64 threads in one group, in = AGX3C_IN_WORDS words, extra inputs AGX3C_IN2_WORDS words each, no init) */
   unsigned grid[3], local[3];  /* dispatch / workgroup size in threads */
   unsigned tgmem;              /* shared memory bytes (cfg.tgmem) */
   unsigned in_words;           /* words of slot 0 */
   unsigned xin_words;          /* words of every extra input slot (2, 3, ...) */
   const uint32_t *init;        /* first words of the out buffer (atomics start from them), rest is sentinel */
   unsigned ninit;
   agx3c_ref_all_fn ref_all;
   unsigned flags;
   const char *notes;
   /* S6 */
   unsigned nargs;              /* kernel argument words (0 = none); they travel by raw pointer-table slots, two 32-bit words per slot */
   unsigned ra_limit;           /* usable registers when compiled by name (0 = all 126): the spill kernels k23 / k24 / k25 / k26 */
};

extern const struct agx3c_kernel *const agx3c_kernel_table[];
extern const unsigned agx3c_kernel_count;

/* Run ref over all lanes. out must hold k->nout words and be sentinel-filled by the caller. */
void agx3c_run_ref(const struct agx3c_kernel *k, const uint32_t *in, const uint32_t *in2,
                   uint32_t *out);

/* ---- S5 geometry and inputs (kernels/agx3c_io.c); the generator is the S0 one, extended behind the S0 words ---- */
#define AGX3C_MAX_SLOTS 8
#define AGX3C_MAX_OUT 4096          /* words of the out region of a kernel-table entry (AGX_KTAB_X_WORDS) */
void agx3c_k_grid(const struct agx3c_kernel *k, unsigned grid[3], unsigned local[3]);
unsigned agx3c_k_in_words(const struct agx3c_kernel *k);
unsigned agx3c_k_xin_words(const struct agx3c_kernel *k);
unsigned agx3c_k_threads(const struct agx3c_kernel *k);
/* seed -> input words of every slot: x[s] must point to agx3c_k_in_words(k) (s = 0) / agx3c_k_xin_words(k) (s >= 2) words for s < max(nbuf, 3) */
void agx3c_gen_inputs_k(const struct agx3c_kernel *k, unsigned seed, uint32_t *const x[AGX3C_MAX_SLOTS]);
/* out (agx3c_k nout words) = init + sentinel, then the reference over the whole dispatch */
void agx3c_run_ref_k(const struct agx3c_kernel *k, uint32_t *const x[AGX3C_MAX_SLOTS], uint32_t *out);
void agx3c_fill_out(const struct agx3c_kernel *k, uint32_t *out);

/* S6 arguments: seed -> args[0..nargs-1] (an independent splitmix64 stream, so the buffers of every seed are the ones of S5), reference with arguments */
void agx3c_gen_args(const struct agx3c_kernel *k, unsigned seed, uint32_t args[16]);
void agx3c_run_ref_ka(const struct agx3c_kernel *k, uint32_t *const x[AGX3C_MAX_SLOTS], const uint32_t *args, uint32_t *out);

/* options + pipeline (nir/agx3c_pipeline.c) */
extern const nir_shader_compiler_options agx3c_nir_options;
bool agx3c_lower_continue(nir_shader *shader);
/* Runs the stage-1 NIR subset with nir_validate after every pass. Returns false on failure
 * (message on stderr). log != NULL: one line per pass. */
bool agx3c_run_pipeline(nir_shader *nir, bool verbose);
bool agx3c_lower_const_arrays(nir_shader *nir);
bool agx3c_promote_const_stores(nir_shader *nir);      /* DYNIDX-DECODE scratch */
unsigned agx3c_lower_const_arrays_buf(nir_shader *nir, unsigned bind, uint32_t *data, unsigned cap);   /* section 15: compute tables -> one constant-data buffer (block bind); returns its words */   /* gaps: dynamic index into a constant local array -> select chain (nir/agx3c_lower_constarr.c) */
bool agx3c_lower_idiv_const(nir_shader *nir);     /* section 14: integer division by a constant only (nir/agx3c_lower_idiv.c) */

#endif
