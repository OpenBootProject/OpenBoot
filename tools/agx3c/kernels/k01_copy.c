// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k01: out[i] = in[i]    (rld, lddev, stdev, wait bit, end) */
#include "kb.h"
static nir_shader *build(void)
{
   struct kb k = kb_begin("k01");
   kb_st(&k, 1, k.byte_off, kb_ld(&k, 0, k.byte_off));
   return kb_finish(&k);
}
static void ref(const struct agx3c_io *io, uint32_t i) { io->out[i] = io->in[i]; }
const struct agx3c_kernel agx3c_k01 = {"k01", "out[i] = in[i]", AGX3C_LANES, 2, 0, 1, build, ref};
