// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The S1-B Windows-owned-RAM bound (host side of the EL2 gpu allow list, openboot/src/el2_agx_map.*).
 *
 * Invariant (S1-B): every page the ASC can walk or be handed must be Windows-owned RAM below the top
 * of the normal memory map. The EL2 side maps only the registered gfx-* carve-outs and refuses the
 * rest; the KMD side must never answer a firmware request with, or build a UAT table in, a page
 * outside Windows-owned RAM (a carve-out, TZ or guard band), and it must refuse before the firmware
 * pointer is returned / before ASC RUN — never allow-all. The carve-outs are published to Windows as
 * EFI reserved (S1-A reservations), so every coherent allocation Windows can make sits below `top`;
 * a PA above `top` therefore means something the invariant forbids, and the caller stops with the
 * status this check returns.
 *
 * `top` is the EXCLUSIVE end of the highest Windows-owned RAM range (on the WDDM glue: the maximum
 * end of MmGetPhysicalMemoryRanges). Pure, header-only: no state, no logging; every caller logs its
 * own refusal line with the PA, length and top.
 *
 * Where the bound is enforced (all before ASC RUN or before the firmware pointer is sent):
 *   - agx_uat.c table_alloc: every UAT page-table page (GPTBAT, bank roots, PDEs, leaves, shared-L2 L3)
 *     passes agx_winram_check when uat->winram_top != 0;
 *   - agx_fwinit.c agx_fwinit_alloc: every firmware buffer PA is verified before any of them is mapped
 *     (agx_bringup maps only after alloc returns);
 *   - agx_rtkit.c handle_buffer_ep: a dynamic RTKit buffer is checked after alloc_coherent and before
 *     the UAT map and the reply word (the firmware pointer).
 *
 * A zero `top` (the field default) means "not supplied": the checks stay off so unarmed probes and
 * host tests run unchanged. The WDDM glue must supply the bound and refuses an armed StartDevice
 * without it (agx_wddm.c), so on hardware the invariant always runs checked; nothing here allows all
 * by default, and no code path widens a refusal into an acceptance. */
#ifndef AGX_WINRAM_H
#define AGX_WINRAM_H

#include "agx.h"

/* AGX_OK: [pa, pa+bytes) lies inside [0, top). AGX_EINVAL: top == 0 (the caller must supply the
 * bound; refusing to check is the glue's job, see the header note) or the range wraps (pa+bytes
 * overflows). AGX_EPOLICY: the range ends above top (or starts there): not Windows-owned RAM. Pure. */
static inline agx_status agx_winram_check(uint64_t pa, uint64_t bytes, uint64_t top)
{
    if (top == 0 || bytes > UINT64_MAX - pa)
        return AGX_EINVAL;
    return pa + bytes <= top ? AGX_OK : AGX_EPOLICY;
}

/* The dev-bound form: AGX_OK when dev == NULL or dev->winram_top == 0 (not supplied, see the header
 * note); otherwise agx_winram_check(pa, bytes, dev->winram_top). Pure, no side effects. */
static inline agx_status agx_winram_dev_check(const agx_dev *dev, uint64_t pa, uint64_t bytes)
{
    if (dev == NULL || dev->winram_top == 0)
        return AGX_OK;
    return agx_winram_check(pa, bytes, dev->winram_top);
}

#endif
