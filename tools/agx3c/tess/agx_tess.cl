// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: Microsoft Corporation
// SPDX-FileCopyrightText: 2023 Alyssa Rosenzweig
// SPDX-FileCopyrightText: 2024 Valve Corporation
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agx3c GG6T: the tessellator kernels (GG6SPEC 3.2 / 7.4 tess_count / tess_emit), one thread per patch,
 * after Mesa 4b2e064a src/asahi/libagx/tessellator.cl (Copyright (c) Microsoft Corporation, MIT; the full
 * notice is in agx_tess.h).  Built to SPIR-V by build.sh; agx3c compiles each entry with the heap as slot 0.
 */
#include "agx_tess.h"

static inline void
agx_tess(global const struct agx_tess_params *p, uint domain, enum poly_tess_mode mode, uint phase)
{
   uint patch = get_global_id(0) + p->base;
   if (patch >= p->count)
      return;
   if (mode == POLY_TESS_MODE_COUNT) {
      global uint *c = agx_counts(p, patch);
      c[0] = c[1] = c[2] = c[3] = 0;
   }
   if (domain == 0)
      poly_tess_tri_process(p, patch, mode);
   else if (domain == 1)
      poly_tess_quad_process(p, patch, mode, phase);
   else
      poly_tess_isoline_process(p, patch, mode);
}

#define K(name, domain, mode, phase) \
   kernel __attribute__((reqd_work_group_size(64, 1, 1))) void name(global uint *heap) { agx_tess((global const struct agx_tess_params *)heap, domain, mode, phase); }
K(agx_tess_tri_count, 0, POLY_TESS_MODE_COUNT, 3)
K(agx_tess_tri_emit, 0, POLY_TESS_MODE_WITH_COUNTS, 3)
K(agx_tess_quad_count, 1, POLY_TESS_MODE_COUNT, 3)
K(agx_tess_quad_emit, 1, POLY_TESS_MODE_WITH_COUNTS, 1)
K(agx_tess_isoline_count, 2, POLY_TESS_MODE_COUNT, 3)
K(agx_tess_isoline_emit, 2, POLY_TESS_MODE_WITH_COUNTS, 3)
K(agx_tess_quad_emit_idx, 1, POLY_TESS_MODE_WITH_COUNTS, 2)
