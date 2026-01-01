// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* k26 (S6): k16 (the divide kernel: 2674 instructions, about 78 registers) under a limit of 32 usable registers: spills in a large kernel with loops (the restoring division). */
#include "kb.h"
nir_shader *agx3c_k16_build(void);
void agx3c_k16_ref(const struct agx3c_io *io, uint32_t i);
const struct agx3c_kernel agx3c_k26 = {"k26", "k16 (udiv / umod / idiv / irem / imod) with 32 usable registers", 640, 3, 0, 1, agx3c_k16_build, agx3c_k16_ref,
                                       .notes = "k16 under a register limit of 32 (it needs about 78): spills; stack frame in the kernel-table entry", .ra_limit = 32};
