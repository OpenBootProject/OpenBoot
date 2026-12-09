// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* W3 part B4 (WIN-DP-IMPL.md "W3 plan v2"): the external displays of the full display path, the WDDM glue. Sources / children 1..4 are displays 1..4 of the EL2 flip service
 * (dcpext0..3, core/agx_xdisp.h decides what each PROBE(d) means). Everything here is behind the registry switch DisplayExt (default 0) AND DisplayMode 3 AND PROBE(0) CAP_DISPLAYS:
 * with DisplayExt 0 AGX_WDISP.ext stays NULL and no function of this file runs; the display-0 code of wddm/agx_wdisp.c only dispatches here through `d->ext` checks
 * (tests/agxkmd_host/check_wext_gated.sh pins that).
 *
 * Moving parts (all PASSIVE except the ISR / DPC / latch):
 *  - the display event line: the ISR (DIRQL) takes the DISPLAY_EV mask from EL2 (one hypercall) once the glue armed it, the DPC wakes the worker thread, the worker PROBEs the displays
 *    named by the mask, agx_xdisp_update decides, DxgkCbIndicateChildStatus reports. Armed after the first QueryChildRelations of the start (dxgkrnl connected the interrupt by then,
 *    INFERRED), then one initial scan of all four displays reads whatever happened before; disarmed at stop.
 *  - per external source one flip thread (a high-resolution grid timer at the mode's refresh + the latch DPC), one agx_fflip instance, CRTC_VSYNC with its VidPnTargetId (= the source).
 *  - the home buffer of a display: contiguous nonpaged, 16 KiB aligned, black, MAPped as slot 7 before any SHOW; freed only after UNMAP 7 answered OK, else kept and logged.
 *  - every wait on EL2 is bounded (a failure ceiling, not a delay): a vanished display (R-UNPLUG: the dock was unplugged while DP was bound) never blocks stop or removal.
 * Plain C header with opaque kernel types where it can. UNTESTED on hardware. */
#ifndef AGX_WEXT_H
#define AGX_WEXT_H

#include <ntddk.h>
#include <dispmprt.h>

#include "agx_wdisp.h"

struct agx_wext;

/* the failure ceilings (not delays: the waits poll an event with a timeout) */
#define AGX_WEXT_MAP_CEIL_US 2000000ull   /* a MAP / UNMAP that stays BUSY */
#define AGX_WEXT_THREAD_JOIN_MS 3000      /* a flip thread that does not end */
#define AGX_WEXT_STOP_MS 100              /* the panel back on home at stop, as agx_wdisp_ff_stop */

/* agx_wdisp_start, at its end (display on, 2B live): NULL when DisplayExt is 0, DisplayMode is not 3 or PROBE(0) shows no CAP_DISPLAYS (logged why); else the ext state (4 more sources / children) */
struct agx_wext *agx_wext_start(AGX_WDISP *d, unsigned copy_forced, unsigned hz_max);
/* agx_wdisp_stop: SHOW home, UNMAP 0..6, UNMAP 7 only if allowed, threads joined, state freed (d->ext NULL). Idempotent. PASSIVE. */
void agx_wext_stop(AGX_WDISP *d);
/* the source / child count the adapter reports: 4 more than the internal panel */
ULONG agx_wext_extra(const AGX_WDISP *d);

/* the DDIs (each is called by agx_wdisp.c only when d->ext is set) */
NTSTATUS agx_wext_query_child_relations(AGX_WDISP *d, PDXGK_CHILD_DESCRIPTOR c, ULONG size); /* fills children 1..4 after child 0; arms the display events on the first call */
NTSTATUS agx_wext_query_child_status(AGX_WDISP *d, PDXGK_CHILD_STATUS s);
NTSTATUS agx_wext_query_device_descriptor(AGX_WDISP *d, ULONG child, PDXGK_DEVICE_DESCRIPTOR desc);
NTSTATUS agx_wext_is_supported_vidpn(AGX_WDISP *d, DXGKARG_ISSUPPORTEDVIDPN *a);
NTSTATUS agx_wext_enum_cofunc(AGX_WDISP *d, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *a);
NTSTATUS agx_wext_commit_vidpn(AGX_WDISP *d, const DXGKARG_COMMITVIDPN *a);
NTSTATUS agx_wext_update_path(AGX_WDISP *d, const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *a);
NTSTATUS agx_wext_recommend_monitor_modes(AGX_WDISP *d, const DXGKARG_RECOMMENDMONITORMODES *a);
NTSTATUS agx_wext_hw_capability(AGX_WDISP *d, DXGKARG_QUERYVIDPNHWCAPABILITY *a);
NTSTATUS agx_wext_set_visibility(AGX_WDISP *d, const DXGKARG_SETVIDPNSOURCEVISIBILITY *a);
NTSTATUS agx_wext_set_source_address(AGX_WDISP *d, const DXGKARG_SETVIDPNSOURCEADDRESS *a);
NTSTATUS agx_wext_set_source_address_mpo3(AGX_WDISP *d, DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *a);
NTSTATUS agx_wext_get_scanline(AGX_WDISP *d, DXGKARG_GETSCANLINE *a);
/* the refresh of the connected external display whose offered mode is w x h, 0 when none */
uint32_t agx_wext_mode_hz(AGX_WDISP *d, uint32_t w, uint32_t h);
/* the scan-out guard (DISPLAY.md 19) for the external sources: a range leaving segment 1 that a display scans moves that display to its home first (the same wait bound
 * AGX_WDISP_GUARD_MS, per source). The flag says whether any external display had to leave. */
BOOLEAN agx_wext_guard(AGX_WDISP *d, int kind, HANDLE h, UINT64 pa, UINT64 bytes, const char *why, BOOLEAN destroy);
BOOLEAN agx_wext_scan_active(const AGX_WDISP *d);

/* the interrupt: ISR (DIRQL; TRUE = a display event was taken, the caller queues the DPC) and DPC (wakes the worker). Both are no-ops until armed and after stop. */
BOOLEAN agx_wext_isr(AGX_WDISP *d);
void agx_wext_dpc(AGX_WDISP *d);

#endif
