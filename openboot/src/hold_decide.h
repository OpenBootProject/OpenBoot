/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The debug-hold verdict (design B2, KIS hold): a pure decision over what the hold module has seen of usb-drd0 so far. */

#ifndef HOLD_DECIDE_H
#define HOLD_DECIDE_H

#include "types.h"

#define HOLD_CONNECT_MS 1500u /* from the gadget coming up to the first bus reset */
#define HOLD_HANDSHAKE_MS 4000u /* OBLink plain-host hold: from the first bus reset to the host's handshake (DTR); later is DARK */

/*
 * DARK: no host in the window, the boot goes on as configured. DEBUG: a host is present (it reset the bus): the boot stays in the debug loop, the debug
 * core and its KIS channel are up, nothing autoboots, the host drives everything over the KIS monitor (`boot auto` lets the stored policy boot).
 * HELD: the old m1n1-proxy hold; hold_decide no longer returns it, the value stays only because boot_policy.c, boot_fail.c and uefi_launch.c
 * (and their host tests) still read the resume flags of that flow.
 */
enum hold_verdict { HOLD_DARK, HOLD_DEBUG, HOLD_HELD };

struct hold_in {
    bool plug_known, plug_present; /* port-controller status of port 0; plug_known false = could not be read */
    bool reset_seen;  /* a bus reset since the gadget came up */
    u32 now_ms;       /* since the gadget came up */
    /* hpm0, read only: the plug bit of STATUS is set AND reg 0x4d holds a "debugusb" record (hpm_debugusb_record): a debug host already asked for debug USB, so its USB2 may never reach
     * dwc3 (the port is native KIS) and no bus reset will come. Used only positively: it never turns a boot dark. */
    bool hpm_debugusb;
    /* OBLink plain-USB hold (OB_HOLD_PLAIN=1, no VDM anywhere): a bus reset alone only proves a host, not an OBLink host. hs_required makes the verdict wait for hs_seen (the
     * host program opened the CDC port: SET_CONTROL_LINE_STATE with DTR) for HOLD_HANDSHAKE_MS after the reset; no handshake = DARK, the boot goes on as configured. All zero = the old rule. */
    bool hs_required, hs_seen;
    u32 reset_ms; /* now_ms of the first bus reset; read only with hs_required */
    /* run-time windows (the ob-hold setting, hold_cfg.h); 0 = the defaults HOLD_CONNECT_MS / HOLD_HANDSHAKE_MS, so every older initializer keeps its meaning */
    u32 connect_ms, handshake_ms;
};

/* true = decided, *out set; false = keep polling */
bool hold_decide(const struct hold_in *in, enum hold_verdict *out);

/*
 * What the verdict means for the debug core (cpu17, the last ADT CPU, reserved by smp_init and started only by dbg_prepare). A started core
 * cannot return to the park loop, so a boot nobody listens to never starts it: DARK = DBG_CORE_NOT_STARTED, and nothing then waits for it, reads
 * its state or needs what it does (no monitor, no KIS console, no stall trace, no framebuffer converter, no SoC WDT re-disarm: dbg_prepare's dark
 * branch checks the WDT once itself). DEBUG (a host reset the bus) starts it.
 */
enum dbg_core_action { DBG_CORE_START, DBG_CORE_NOT_STARTED };
enum dbg_core_action hold_debug_core_action(enum hold_verdict v);

#endif
