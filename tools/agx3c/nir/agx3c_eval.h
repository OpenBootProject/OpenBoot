// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#ifndef AGX3C_EVAL_H
#define AGX3C_EVAL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nir.h"

struct agx3c_bufs {
   uint32_t *buf[8];
   unsigned words[8];
   const uint32_t *args;     /* S6: kernel arguments (load_push_constant), NULL = none */
   unsigned nargs;
};

/* one invocation (gid = global_invocation_id.x); false + err text on an evaluation error */
bool agx3c_nir_eval(nir_shader *nir, struct agx3c_bufs *bufs, uint32_t gid, char *err,
                    size_t errsz);

/* S5: one invocation of a multi-dimensional dispatch. local = workgroup size in threads, grid = dispatch size in threads.
 * Barriers and shared memory are not modelled (a lane runs on its own): such a kernel is reported as an error. */
struct agx3c_thread {
   uint32_t gid[3], lid[3], wg[3], local[3], grid[3];
};
bool agx3c_nir_eval_thread(nir_shader *nir, struct agx3c_bufs *bufs, const struct agx3c_thread *t, char *err,
                           size_t errsz);
/* constant-folding oracle, straight-line kernels only; does not modify orig */
bool agx3c_nir_fold_lane(const nir_shader *orig, struct agx3c_bufs *bufs, uint32_t gid,
                         char *err, size_t errsz);
#endif
