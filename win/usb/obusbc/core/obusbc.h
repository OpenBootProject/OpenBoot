/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obusbc core: the dwc3 and ATC glue of one USB-C port, independent of KMDF. It replays, through struct obusbc_os, the register
 * sequence the raw host (openboot/src/openboot_usb_raw.c) and usb_phy_bringup (openboot/src/usb.c) run before launch, and the
 * Linux dwc3-apple teardown order (apple-usb-runtime.md Q1). It never writes the xHCI registers (dwc3 reg[0] below 0xc100,
 * USBXHCI's) and has no PMGR, power block or DART access (S4 stays at EL2). Polled waits are bounded; a failed step returns at once. */
#ifndef OBUSBC_H
#define OBUSBC_H

#include "obusbc_os.h"

#define OBUSBC_MAX_TUNABLES 48u
#define OBUSBC_OK 0
#define OBUSBC_ERR_ARG (-1)
#define OBUSBC_ERR_TIMEOUT (-2)
#define OBUSBC_ERR_STATE (-3)
#define OBUSBC_CONFIG_WAIT_MS 50u   /* the raw host's 50 x 1 ms wait on CONFIG bit 0x8000, openboot_usb_raw.c:185 */
#define OBUSBC_SOFTRESET_US 100000u /* upper bound on a dwc3 soft reset, the raw host's 100 ms class */

struct obusbc_tunable {
    u8 win;
    u8 rsvd[3];
    u32 off;
    u32 mask;
    u32 val;
}; /* rmw: v = (v & ~mask) | val */
struct obusbc_cfg {
    const struct obusbc_tunable *tun;
    u32 ntun;
};
struct obusbc_state {
    u32 up;
    u32 replugs;
};

/* PHY RUN, mux DUMMY, dwc3 host role, host tunables, dwc3 reset, then the cfg tunables. Fills state.up on OK. */
int obusbc_bringup(const struct obusbc_os *, const struct obusbc_cfg *, struct obusbc_state *);
/* Linux order (AR Q1): SUSPHY on, pipe mux back to DUMMY, dwc3 soft reset, ATC reset assert. Steps AR does not give stay out:
 * UNRESOLVED (gate G4) the USB2 PHY power-down register of the assert ( names it, AR does not) and the
 * eUSB2 repeater reset (UP17). The cfg tunables are not replayed: they are bring-up data. */
int obusbc_teardown(const struct obusbc_os *, const struct obusbc_cfg *, struct obusbc_state *);
/* teardown then bringup; replugs++ on OK */
int obusbc_replug(const struct obusbc_os *, const struct obusbc_cfg *, struct obusbc_state *);

/* internal, shared by the three units */
static inline void obusbc_rmw(const struct obusbc_os *os, enum obusbc_win w, u32 off, u32 clear, u32 set)
{
    os->wr32(os->ctx, w, off, (os->rd32(os->ctx, w, off) & ~clear) | set);
}
void obusbc_atc_phy_run(const struct obusbc_os *);
void obusbc_atc_susphy_on_and_dummy(const struct obusbc_os *);
void obusbc_atc_reset_assert(const struct obusbc_os *);
void obusbc_dwc3_host_role(const struct obusbc_os *);
void obusbc_dwc3_host_tunables(const struct obusbc_os *);
int obusbc_dwc3_reset(const struct obusbc_os *);
int obusbc_dwc3_soft_reset(const struct obusbc_os *);
void obusbc_dwc3_cfg_tunables(const struct obusbc_os *, const struct obusbc_cfg *);

#endif
