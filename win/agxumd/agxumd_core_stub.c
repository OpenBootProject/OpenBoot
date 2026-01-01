// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The core's agx_render_replay.c is linked unchanged (it is the loader and relocator of the render-pass template).  Its agx_rpl_knobs functions reference
 * agx_rnd_cfg_set (agx_render.c, the kernel driver's render state), which the UMD never calls: this stub only satisfies the linker, in the DLL and in the host tests. */
#include "agx_render.h"

agx_status agx_rnd_cfg_set(struct agx_rnd_cfg *c, unsigned id, uint64_t v)
{
    (void)c;
    (void)id;
    (void)v;
    return AGX_EINVAL;
}
