// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#ifndef AGX3_EXTRA_H
#define AGX3_EXTRA_H
#include "nir.h"
struct agx3_extra {
   const char *name, *desc;
   unsigned nout, nbuf;
   nir_shader *(*build)(void);
};
extern const struct agx3_extra agx3_extras[];
/* desc = the expected error text (a substring of 'unsupported: ...' or the allocation error) */
extern const struct agx3_extra agx3_unsupported[];
/* S2: control-flow extras (agx3c_extra_cf.c) and the shapes the back end must refuse */
extern const struct agx3_extra agx3_extras_cf[];
extern const struct agx3_extra agx3_unsupported_cf[];
/* S5 (agx3c_extra_s5.c): memory / ABI refusals, each names its blocking question or hardware status */
extern const struct agx3_extra agx3_unsupported_s5[];
/* S6 (agx3c_extra_s6.c): kernel-argument refusals */
extern const struct agx3_extra agx3_unsupported_s6[];
/* S4 (agx3c_s4.c): stress kernels, the fuzz generator, and the json writer of agx3c_main.c shared with them */
extern const struct agx3_extra agx3_s4_kernels[];
int agx3c_s4_main(int argc, char **argv);
#include "agx3c_kernels.h"
struct agx3_shader_info;
void agx3c_write_json(const char *path, const struct agx3c_kernel *k, const struct agx3_shader_info *info, unsigned nseeds);
#endif
