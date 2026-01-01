// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GPU power: the kext's Fender power-on order and its reverse, the hardware tail of the
 * idle power-off (§18.7). Each function performs the observation steps in order and stops at the first step whose
 * hardware detail the observation leaves UNRESOLVED, returning AGX_EUNRESOLVED after logging it.
 *
 * Polarity ( [PROVEN poll]): the GFX PS word
 * 0x2300e80110 bits 7:4 are the actual level, 0xf = on, 0 = off. halWaitForFenderPowerGate polls that nibble for
 * 0 and is the POWER-OFF wait: power-on waits for 0xf, power-off waits for 0, never the other way round.
 *
 * Outside this module:
 *  - The sgx nub's clock/power gates 0x268;0x267 (AGX_PMGR_GATE_ID_*) are enabled by AppleARMIODevice::enableDeviceClock /
 *    enableDevicePower, called from the kext's Fender enable path and not by the kext's own PMGR code
 *. K-24 is closed by (request mcp-20261109-044941): 0x268 = device 616 (GFX_SGX) and
 *    0x267 = device 615 (GFX_BUSY) have NO PS word of their own (ADT flag byte 0x10, bit 4; ps_ref 0 decodes to the CPU-core-0 placeholder
 *    0x280600000, which is never touched); the clock-gate call is the parent recursion AFR, GPX, GFX (each written only if not already on),
 *    the power-gate call is a _wasDeviceDisabled status query with no write, and one IODelay(10) follows both calls on enable (none on
 *    disable). agx_power_sgx_toggle is that step; agx_power_on runs it after the domain step (26.3 order for a bare-metal port).
 *  - The firmware side of the idle power-off is the device-control opcode 10 (GPUIdlePowerOff, flags 3,
 *    payload u32 +4 = bool) submitted through agx_chan and waited on with the completion poll, then the four
 *    power assertions released . agx_power_off is called
 *    after that entry has completed. */
#ifndef AGX_POWER_H
#define AGX_POWER_H

#include "agx.h"

#include <stdbool.h>

/* Power on: PMGR domains AFR, GPX, GFX (ApplePMGR's parent order, VR2 Q5 for a bare-metal port), then agx_power_sgx_toggle(on) with its one 10 us delay,
 * then dynamic Fender gating enabled. Up to and including the toggle's delay only the three PS words are accessed (the 0x280600000 placeholder
 * never); the rest of the GPU window (FENDER_DYN_GATE, chip info at 0xd04000) only after. Power off: dynamic gating disabled, the sgx off step
 * (no write, no delay), the firmware drain, the domains down. */
agx_status agx_power_on(agx_dev *dev);
/* Power off is refused with AGX_EPOLICY (nothing read, written or delayed) unless dev->power_off_allowed is set (Ruling D-6). */
agx_status agx_power_off(agx_dev *dev);
/* Task E: agx_power_off for a firmware the host has already halted (both ASC RUN bits verified clear): the same sequence without the firmware drain
 * wait, which is for a running firmware. Same policy gate (dev->power_off_allowed, Ruling D-6). Defined in agx_power.c. */
agx_status agx_power_off_stopped(agx_dev *dev);
/* Task E: one log line with the eight power words of the `agxpwr` probe (ps_gfx, GPX, AFR, CS, four GFX-die group words), read only. */
void agx_power_dump_words(agx_dev *dev, const char *when, const char *dom);
/* Task E, the task notes 5(c): the PMGR reset pulse on the GFX PS word (variant 1 = the m1n1 pulse, 2 = macOS' longer sequence); documented at the definition. AGX_EPOLICY (nothing written) when the
 * domain is not active, AGX_EIO when the word does not end active with bit 11 clear. Only the stop path calls it, after the firmware is halted and the tables are torn down. */
agx_status agx_power_gfx_reset_pulse(agx_dev *dev, unsigned variant);

/* Read-only: true when the GFX PS word's actual level (bits 7:4) is 0xf. Writes nothing. The PS island
 * 0x2300e8xxxx is the PMGR's own register space and is readable with the GFX domain off (
 * [PROVEN by the kext's own poll]); the rest of the 0x2300000000 window (chip info at 0xd04000) is touched only
 * once agx_power_on has returned AGX_OK, i.e. after the sgx toggle. */
bool agx_power_gfx_is_on(agx_dev *dev);

/* The sgx nub's clock gate + power gate pair. on: if the GFX PS word's actual level is not 0xf it is
 * rewritten through agx_power_domain_set (status of that call on failure), otherwise nothing is written; then one 10 us agx_udelay. The
 * power-gate call is a status query in the kext and does nothing here. Never touches 0x280600000. off: no write, no delay, AGX_OK
 * (agx_power_domains_off powers GFX and AFR down). Called by agx_power_on / agx_power_off after / before the domain step; exported for tests. */
agx_status agx_power_sgx_toggle(agx_dev *dev, bool on);
/* The dynamic Fender gating word FENDER_DYN_GATE (GPU window +0xd06030) for the timing series of `agxfw render 19` bit 20: read; the power-off path's disable step
 * (word |= bit 2); write back a word read before. The caller checks that the GPU window is readable. */
uint32_t agx_power_fender_dyn_gate_read(agx_dev *dev);
void agx_power_fender_dyn_gate_disable(agx_dev *dev);
void agx_power_fender_dyn_gate_restore(agx_dev *dev, uint32_t saved);

/* PMGR domain step (
 * the observed behaviour:56-63, :153-158). The kext writes none of this; on Windows the driver
 * owns it. One domain = one PMGR device; ps_off is its PS word as an offset in the GPU window, or AGX_PMGR_PS_NONE
 * when the device has no PS word of its own (it follows its parent): then nothing is read or written and the step
 * is AGX_OK, whichever direction. */
#define AGX_PMGR_PS_NONE 0xffffffffu
#define AGX_PMGR_GFX_DOMAIN_COUNT 5u

typedef struct agx_pmgr_domain {
    const char *name;
    uint32_t device_id; /* PMGR device id == ADT gate id */
    uint32_t ps_off;    /* PS word at gfx_base + ps_off, or AGX_PMGR_PS_NONE */
    bool power_down;    /* power-off drives the word to 0; false = left alone (no observation evidence that anything turns it off) */
    const char *note;   /* why the entry is the way it is; logged when the step writes nothing */
} agx_pmgr_domain;

/* AFR, GPX, GFX, GFX_ASC, GFX_SGX: parents first in ApplePMGR's index order (AFR = parent 0, GPX = parent 1; VR2 Q5 [PROVEN],
 * replaces the GPX-first order); GFX_BUSY (0x267) is a run-time gate of the platform layer and is not in the sequence
 * */
extern const agx_pmgr_domain agx_pmgr_gfx_domains[AGX_PMGR_GFX_DOMAIN_COUNT];

/* Drive one domain to on (target 0xf) or off (target 0) and wait up to 8 ms (AGX_PMGR_PS_WAIT_US) for its actual level;
 * AGX_ETIMEDOUT if the read after the deadline still misses it. Power-up of a word with the auto-PM bit 28 set and not
 * already on: old target field 0xf -> WRITE A (old & 0xeffffcff), wait, WRITE B ((A & 0xfffffcf0) | 0xf), wait (VR2 Q5);
 * any other old target field -> AGX_EUNRESOLVED, no write (ApplePMGR panics there). A domain with no PS word, or one with
 * power_down false when going off, is AGX_OK with no access. */
agx_status agx_power_domain_set(agx_dev *dev, const agx_pmgr_domain *d, bool on);
/* The domains in table order for on, reverse order for off; stops at the first non-OK status */
agx_status agx_power_domains_apply(agx_dev *dev, const agx_pmgr_domain *tbl, size_t n, bool on);
agx_status agx_power_domains_on(agx_dev *dev);
agx_status agx_power_domains_off(agx_dev *dev);

#endif
