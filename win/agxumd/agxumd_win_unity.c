// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_win_unity.c - one translation unit for every source that includes the Windows D3D10/D3D12 DDI headers.
 * Those headers define non-static const objects (D3D10_*_COUNT and friends) in C, which collide at link time
 * (LNK2005) when two .c files include them; one TU avoids the collision without /FORCE:MULTIPLE.
 * The portable core (agx_submit_abi.c, agxumd_cmd.c, agxumd_shader.c) is compiled separately and never
 * includes Windows headers. */
#include "agxumd_log.c"
#include "agxumd_adapter.c"
#include "agxumd_ddi_dev.c"
#include "agxumd_ddi_queue.c"
#include "agxumd_ddi_list.c"
#include "agxumd_ddi_gen.c"
#include "agxumd_ddi_video.c"
#include "agxumd_kmt_win.c"
#include "agxumd_blob_win.c"
#include "agxumd_ddi11_gen.c"
#include "agxumd_ddi_d3d11.c"
#include "agxumd_ddi_video11.c"
#include "agxumd_ddi_d3d11_draw.c"
#include "agxumd_d3d10probe.c"
