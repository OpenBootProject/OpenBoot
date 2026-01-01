// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_kmt_win.h - constructor of the Windows implementation of agxumd_kmt.h. */
#ifndef AGXUMD_KMT_WIN_H
#define AGXUMD_KMT_WIN_H

#include "agxumd_win.h"
#include "agxumd_kmt.h"

typedef struct agx_kmt_win_args {
    D3D12DDI_HRTDEVICE hRTDevice;
    D3D12DDI_HRTADAPTER hRTAdapter;                            /* PERF.md section 13: pfnEscapeCb's first parameter is the adapter (d3dumddi.h PFND3DDDI_ESCAPECB) */
    const D3DDDI_DEVICECALLBACKS *kt;                          /* D3DDDIARG_CREATEDEVICE::pKTCallbacks */
    const D3D12DDI_CORELAYER_DEVICECALLBACKS_0050 *um;         /* p12UMCallbacks_0050 (NULL in D3D11 mode) */
    int d3d11;                                                 /* D3D11-UMD.md U0: the device is a D3D11 runtime device: the six core-layer calls go through kt (D3DDDI_DEVICECALLBACKS), hRTDevice.handle is the D3D11 runtime device handle */
} agx_kmt_win_args;

/* Creates the device's paging queue (the runtime requires one for GpuMmu mapping and residency). */
agx_kmt *agx_kmt_win_open(const agx_kmt_win_args *args);

/* PRIMARYLOSS.md: once per process (OpenAdapter12), the adapter answers d3d12core's ALLOW_DISPLAY gate reads (KMTQAITYPE_ADAPTERTYPE, KMTQAITYPE_DIRECTFLIP_SUPPORT) for every adapter, logged; ours
 * (UMDRIVERNAME DX12 names agxumd) fills g_agx_primary_in.  CreateHeapAndResource logs the gate's prediction against the heap flags the runtime passed. */
#include "agxumd_primary.h"
extern struct agx_primary_gate_in g_agx_primary_in;
void agx_kmt_win_display_caps(void);

#endif
