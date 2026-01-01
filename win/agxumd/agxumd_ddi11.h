// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_ddi11.h - Windows-side declarations of the native D3D11 UMD (D3D11-UMD.md U0).  Included by agxumd_ddi11_gen.h (generated) and agxumd_ddi_d3d11.c. */
#ifndef AGXUMD_DDI11_H
#define AGXUMD_DDI11_H
#include "agxumd_ddi.h"
#include "agxumd_ddi11_policy.h"

typedef struct agx_d3d11_stub_obj { char pad[64]; } agx_d3d11_stub_obj;     /* what a stubbed CalcPrivate*Size answers (the matching Create* fails with E_NOTIMPL) */
/* an entry of the table that has no implementation: logs "d3d11.<name>" once and acts by mode (AGX_D3D11_STUB_* of the generated agxumd_ddi11_policy.h, INTEGRATION 145):
 * LOG = log only, NOTIMPL = device error E_NOTIMPL, OOM = device error E_OUTOFMEMORY (a failed create, the device lives), NOOP = accepted (the default-state setters of HS / DS / GS / SO) */
void agx_d3d11_stub_hit(D3D10DDI_HDEVICE h, const char *name, int *once, int mode);
void agx_d3d11_stub_hit_nodev(const char *name, int *once);
/* does an array of n handles (each a struct holding one pointer) bind anything? (the NOOP stubs log a non-NULL bind once) */
static __inline int agx_d3d11_any_handle(const void *arr, UINT n)
{
    const void *const *h = (const void *const *)arr;
    UINT i;

    if (!h)
        return 0;
    for (i = 0; i < n && i < 128u; i++)
        if (h[i])
            return 1;
    return 0;
}
/* OpenAdapter10_2 for the D3D11 runtime (agxumd_d3d10probe.c dispatches on the interface major) */
HRESULT agx_d3d11_open_adapter(D3D10DDIARG_OPENADAPTER *pArgs);
#endif
