// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* DISPLAY.md 8 (055): agxkmd as a display-only driver (KMDOD). Registry DisplayOnly 1 together with DisplayMode 1, read at DriverEntry (wddm/agx_wddm.c): the image then registers the display-only
 * DDI table of dod/agx_dod.c (DxgkInitializeDisplayOnlyDriver) instead of the full one. No render node, no GPU, no UMD, no segment: DWM renders with WARP, the Basic Display path, and every frame
 * reaches the POST buffer through DxgkDdiPresentDisplayOnly (a CPU copy of the dirty rectangles). The stage 2A configuration that needs no GPU at all.
 * The same source file builds agxdod.sys (dod/build-dod.cmd); here AGXDOD_EMBEDDED renames its DriverEntry and adds the crumb lines of this driver. UNTESTED on hardware. */
#define AGXDOD_EMBEDDED 1
#define DriverEntry agx_wdod_driver_entry
#include "../dod/agx_dod.c"
#undef DriverEntry
