// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GG1: writes data/gg1_shapes.tsv, the layout / pitch / size agx_d11_resource_sizes gave on r176 (a development stream ba14403f) for a grid of D3D11 texture shapes, so that test_d3d11res can
 * prove "a shape accepted before keeps its layout / pitch / size".  Build with the SRC_d11 sources of the Makefile (see `make gg1_shapes`); GG1_NEW selects the post-change signature.
 * The checked-in tsv was generated from r176 BEFORE agxumd_d11res.c changed; re-running this on the new code only serves to diff the accepted rows. */
#include <stdio.h>
#include <string.h>
#include "agx_submit_abi.h"
#include "agxumd_d11ctx.h"
#include "agxumd_d11res.h"
#include "agxumd_d3d11.h"

static const struct { unsigned dim, w, h, d, mips, array, samples, bind, usage; } S[] = {
    {2,512,1,1,1,1,1,0x8,0},{2,512,1,1,10,1,1,0x8,0},{2,512,1,1,1,4,1,0x8,0},{2,512,1,1,1,1,1,0x20,0},
    {3,512,512,1,1,1,1,0x8,0},{3,512,512,1,10,1,1,0x8,0},{3,512,512,1,1,4,1,0x8,0},{3,512,512,1,10,4,1,0x8,0},
    {3,512,512,1,1,1,1,0x28,0},{3,512,512,1,10,1,1,0x28,0},{3,512,512,1,1,4,1,0x28,0},
    {3,8,8,1,1,1,1,0x8,0},{3,8,8,1,4,1,1,0x8,0},{3,32,32,1,1,6,1,0x8,0},{3,100,60,1,7,1,1,0x8,0},{3,33,17,1,6,3,1,0x8,0},
    {3,640,480,1,1,1,1,0x40,0},{3,640,480,1,4,1,1,0x40,0},{3,640,480,1,1,4,1,0x40,0},{3,640,480,1,1,1,1,0x48,0},
    {3,640,480,1,1,1,1,0x100,0},{3,64,64,1,1,1,1,0x128,0},{3,64,64,1,1,1,4,0x20,0},{3,64,64,1,1,1,4,0x40,0},
    {4,64,64,8,1,1,1,0x8,0},{4,16,16,16,5,1,1,0x8,0},{4,64,64,8,1,1,1,0x20,0},
    {5,64,64,1,1,6,1,0x8,0},{5,64,64,1,7,6,1,0x8,0},
    {3,64,64,1,1,1,1,0,3},{3,64,64,1,4,1,1,0,3},{3,64,64,1,1,4,1,0,3},{2,64,1,1,1,1,1,0,3},{4,16,16,4,1,1,1,0,3},{3,130,70,1,1,1,1,0,3},
    {3,256,256,1,1,1,1,0x8,2},{3,256,256,1,1,1,1,0x8,1},{3,16384,4,1,1,1,1,0x8,0},{3,20000,4,1,1,1,1,0x8,0}
};

int main(void)
{
    puts("# dim w h depth mips array samples bind usage fmt | rc layout pitch size linrt fixed fva support  (r176 ba14403f agx_d11_resource_sizes)");
    for (unsigned s = 0; s < sizeof S / sizeof S[0]; s++)
        for (unsigned f = 1; f <= 132; f++) {
            agx_d11_res r;
            uint32_t lay = 0, pitch = 0, linrt = 0;
            uint64_t size = 0, fva = 0;
            int fixed = 0, rc;
            const char *why = "";

            if (f > 115 && f < 130)
                continue;
            memset(&r, 0, sizeof r);
            r.dim = S[s].dim; r.width = S[s].w; r.height = S[s].h; r.depth = S[s].d; r.mips = S[s].mips; r.array = S[s].array; r.samples = S[s].samples;
            r.bind = S[s].bind; r.usage = S[s].usage; r.dxgi_format = f;
#ifdef GG1_NEW
            { int mem = 0; rc = agx_d11_resource_sizes(&r, &lay, &pitch, &size, &linrt, &fixed, &fva, &why, &mem); if (mem) continue; }
#else
            rc = agx_d11_resource_sizes(&r, &lay, &pitch, &size, &linrt, &fixed, &fva, &why);
#endif
            printf("%u %u %u %u %u %u %u 0x%x %u %u | %d %u %u %llu %u %d %llu %u\n", S[s].dim, S[s].w, S[s].h, S[s].d, S[s].mips, S[s].array, S[s].samples, S[s].bind, S[s].usage, f,
                   rc, lay, pitch, (unsigned long long)size, linrt, fixed, (unsigned long long)fva, agx_format_support(f) ? 1u : 0u);
        }
    return 0;
}
