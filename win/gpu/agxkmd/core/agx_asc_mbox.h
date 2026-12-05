// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* ASC mailbox of the GFX coprocessor (AppleASCWrapV6 layout) and the CPU start.
 *
 * All offsets are relative to dev->asc_base = ADT reg index 0 of gfx-asc, the 0x88000-byte core
 * block at 0x2302600000 (gfx1-asc: 0x2302e00000). [PROVEN]
 *
 * observation page abbreviations used in the provenance comments of this module:
 *   V6    = the observed behaviour
 *   RTB   = the observed behaviour
 *   G17X  = the observed behaviour
 *   NODES = drivers/com.apple.driver.AppleA7IOP-ASCWrap-v6/asc-nodes.tsv
 *   AGX   = the observed behaviour
 *   README = the project notes
 * relayed by and kb-agx-firmware.md.
 * observation pass 11 binds gfx-asc to AppleASCWrapV6 with the mailbox at reg[0]+0x8000 ( [PROVEN]),
 * which supersedes the older UNRESOLVED at ; the binding is settled, not open. */
#ifndef AGX_ASC_MBOX_H
#define AGX_ASC_MBOX_H

#include <stdbool.h>
#include "agx.h"
#include "agx_regs.h"

/* polling step of the mailbox waits */
#define AGX_MBOX_POLL_US 10

/* One attempt, no wait: write one 16-byte item if INBOX0_CTRL FULL is clear, else AGX_EAGAIN. The caller holds the
 * agx_os tx lock (the two data writes must not interleave with another sender's). Callable at DISPATCH_LEVEL. */
agx_status agx_mbox_try_send_locked(agx_dev *dev, uint64_t msg0, uint64_t msg1);
/* Write one 16-byte item once INBOX0_CTRL FULL is clear; AGX_ETIMEDOUT after timeout_us. PASSIVE_LEVEL ONLY (bring-up):
 * it polls for up to timeout_us. Each attempt takes the tx lock by itself and drops it before the next poll delay, so
 * no lock is held across a wait. At DISPATCH_LEVEL use agx_rtkit_send_kick or the DPC drain, which never wait. */
agx_status agx_mbox_send(agx_dev *dev, uint64_t msg0, uint64_t msg1, uint32_t timeout_us);
/* Read one 16-byte item once a message is pending; AGX_ETIMEDOUT after timeout_us. */
agx_status agx_mbox_recv(agx_dev *dev, uint64_t *msg0, uint64_t *msg1, uint32_t timeout_us);
bool agx_mbox_rx_ready(agx_dev *dev);
/* OUTBOX0_CTRL bit 0, the hardware enable of the outbox-not-empty line to the host AIC (AIC 2800, level-triggered
 * 17.1-17.2 [PROVEN]). A read-modify-write exactly like AppleASCWrapV6::_enableOutbox: read 0x8114,
 * replace bit 0, write it back; every other bit goes back as read (never a constant mask). Callers: agx_asc_start (PASSIVE,
 * nothing else touches the register yet), and agx_rtkit.c after the hand-off: the hand-off and teardown callbacks, the ISR's ring-overflow
 * gate-off (agx_rtkit_isr_pull) and the DPC's release callback that enables it again. All of those run under the interrupt lock (inside
 * agx_sync_isr or in the ISR itself), so the RMW has no concurrent writer. INBOX0_CTRL (2797's register) has no
 * host gate and is never written. */
void agx_asc_outbox_gate(agx_dev *dev, bool on);
/* The device writes of AppleA7IOP::startCPUWithOptions: enable the outbox (dev->asc_outbox_late == 0, macOS order
 * [PROVEN]) or clear the bit and leave it for the hand-off (asc_outbox_late == 1), then set RUN. The firmware is iBoot-preloaded,
 * so no RVBAR write; power gates and UAT are other modules' steps. Marks dev->asc_started.
 * Precondition: the RVBAR qword (gfx_base + AGX_OFF_ASC_GFX_RVBAR) has bit 0 set (AGX_ASC_RVBAR_LOADED); otherwise it logs
 * "agx: fw-not-loaded rvbar=0x%llx", returns AGX_EUNRESOLVED and writes nothing (design 8.6). CPU_CONTROL gets RUN only when RUN is
 * clear; a running ASC is left alone. */
agx_status agx_asc_start(agx_dev *dev);

/* Read-only snapshot of the ASC (four reads, no write, never a mailbox data word). */
struct agx_asc_state { uint32_t cpu_control, idle_status, outbox_ctrl; uint64_t rvbar; };
/* CPU_CONTROL (asc+0x44), IDLE_STATUS (asc+0x8000), OUTBOX0_CTRL (asc+0x8114), RVBAR qword (gfx_base + agx_asc_rvbar_off(dev)).
 * AGX_EINVAL on NULL. */
agx_status agx_asc_state_read(agx_dev *dev, struct agx_asc_state *out);
/* dev->asc_rvbar_off, or AGX_OFF_ASC_GFX_RVBAR when it is 0 (gfx-asc). gfx1-asc: AGX_OFF_ASC_GFX1_REG1, offset 0 of its reg[1]
 * (INFERRED from gfx-asc's reg[1] layout: both reg[1] blocks are 0x800000 apart like the two core blocks). */
uint32_t agx_asc_rvbar_off(const agx_dev *dev);
/* bit 0: image loaded by iBoot; G17X 18.4 "_mapFirmware" [PROVEN code]; the value on hardware is HWQ-A6 [UNRESOLVED] */
#define AGX_ASC_RVBAR_LOADED 1ull

#endif
