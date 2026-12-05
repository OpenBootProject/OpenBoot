// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_power.h"
#include "agx_fwinit.h"
#include "agx_regs.h"

#include <stdbool.h>

/* The AGX kext polls the GFX PS word (FENDER_PG_STATUS) with IODelay(10) and no timeout (
 *); ApplePMGR's own PS wait is bounded by 8 ms of mach time (AGX_PMGR_PS_WAIT_US, VR2 Q5). The step and the
 * bound live in agx_regs.h. */
#define PS_POLL_US AGX_PMGR_PS_POLL_US
/* waitForFirmwarePowerOff sleeps IOSleep(10) = 10 ms between polls with no timeout; the bound is ours */
#define FW_POWER_OFF_POLL_US  10000u
#define FW_POWER_OFF_POLL_MAX 100u

/* Task E, power-up of a restart after a full stop (hardware run rs2-0.4-1: GFX PS word 0x0f04080f written, actual level never left 0 within 8 ms). Three read-mostly diagnostic /
 * candidate knobs, compile-time, default 0 = the code below behaves byte for byte as before (the register write log of every existing test is unchanged):
 *  AGX_PWR_ON_WAIT_MS=<n>  wait up to n ms (instead of the ApplePMGR 8 ms, AGX_PMGR_PS_WAIT_US) for the 0xf actual level of a power-up, printing the PS word every 10 ms while it changes and at
 *                          least every 100 ms. Source: the AGX kext polls this very word with no timeout, so a longer wait is within what the kext does.
 *  AGX_PWR_ON_ORDER=0|1    0 = AFR, GPX, GFX (ApplePMGR's parent walk, VR2 Q5 [PROVEN], today); 1 = GPX, AFR, GFX, the earlier 21.7 order that agx_power_on's comments name
 *. No other order is named by any source of ours; GFX before AFR is NOT documented: Q23.
 *  AGX_PWR_PARENTS=1       before and after each PS write print the eight power words the `agxpwr` probe reads (openboot/src/dbg/dbg_agxpwr.c agxpwr_words[]: ps_gfx, GPX, AFR, CS and
 *                          the four GFX-die group words; addresses observation AppleT6050PMGR regmap 0x82 +0x100000/+0x108000/+0x110000 and regmap 0x7b +0x4000, recon-unk-Q5.md 4.1 [PROVEN
 *                          addresses]), so that a parent that is off shows up. Reads only. On a failed power-up the EL2 host (agx_fwboot.c) prints the eight words once more whatever the flag says (agx_power_dump_words; not done inside the core, the host tests count its reads).
 * Not implemented, no source documents them as a power-up step (QUESTIONS.md Q22..Q26): writing the retention bits 9:8 back, the DEV_DISABLE / RESET sequence of pmgr.c:293-317 on GFX (it needs the
 * actual level to be ACTIVE first), anything about bit 11 (0x800, which no source of ours names). */
#ifndef AGX_PWR_ON_WAIT_MS
#define AGX_PWR_ON_WAIT_MS 0
#endif
#ifndef AGX_PWR_ON_ORDER
#define AGX_PWR_ON_ORDER 0
#endif
#ifndef AGX_PWR_PARENTS
#define AGX_PWR_PARENTS 0
#endif
/* Candidates from the task notes (the hardware run owns these recipes; section numbers below are that file's). The PS word layout it confirms (m1n1 pmgr.c:11-20):
 * 31 RESET, 28 AUTO_ENABLE, 27:24 PS_AUTO, 19:16 min, 11 status (m1n1 "PARENT_OFF", macOS order "ack pending": unsettled), 10 DEV_DISABLE, 9 WAS_CLKGATED, 8 WAS_PWRGATED, 7:4 actual, 3:0 target.
 *  AGX_PWR_ON_CLR11=1  5(b)2: the GFX power-up write clears bit 11 in the same write as target 0xf: (old & ~0x800 & 0xfffffcf0) | 0xf (the observation write rule keeps bits 11:10, a deliberate deviation)
 *  AGX_PWR_ON_DIS10=1  5(b)3: first write old | 0x400 (DEV_DISABLE) and read it back (does bit 11 clear?), then the target write with bits 11 and 10 as read, and DEV_DISABLE released after the level is reached
 *                      (the m1n1 pulse ends with it cleared too, pmgr.c:313-314; 5(b)3 writes 0x0f04000f)
 *  AGX_PWR_OFF_NORET=1 5(b)4: the GFX and AFR off write WITHOUT the 0x300 retention bits: (old & 0xfffffcf0), the m1n1 style: openboot/src/pmgr.c pmgr_set_mode masks AUTO_ENABLE | WAS_CLKGATED |
 *                      WAS_PWRGATED | TARGET and writes the target (which clears 9:8 and 28; bit 28 is 0 in these words). Without the flag the off write is the kext's (ORs 0x300).
 *  The GFX off also prints a time series of ps_gfx and 0x2300f04000 at 0, 1, 10, 100, 1000 ms after the write when AGX_PWR_OFF_NORET or AGX_PWR_PARENTS is set (5(a)3). */
#ifndef AGX_PWR_ON_CLR11
#define AGX_PWR_ON_CLR11 0
#endif
#ifndef AGX_PWR_ON_DIS10
#define AGX_PWR_ON_DIS10 0
#endif
#ifndef AGX_PWR_OFF_NORET
#define AGX_PWR_OFF_NORET 0
#endif
#define PS_B11 0x00000800u
#define PS_B10 0x00000400u
#define PS_B31 0x80000000u
#define PS_DIE_F04000 0x2300f04000ull
/* the confirmed layout, as printf arguments (matching PS_FIELDS_FMT) */
#define PS_FIELDS_FMT "[tgt 0x%x act 0x%x b11 %u b10 %u b9 %u b8 %u auto 0x%x min 0x%x b28 %u b31 %u]"
#define PS_FIELDS(v) (unsigned)((v) & 0xf), (unsigned)((v) >> 4 & 0xf), (unsigned)((v) >> 11 & 1), (unsigned)((v) >> 10 & 1), (unsigned)((v) >> 9 & 1), (unsigned)((v) >> 8 & 1), \
                     (unsigned)((v) >> 24 & 0xf), (unsigned)((v) >> 16 & 0xf), (unsigned)((v) >> 28 & 1), (unsigned)((v) >> 31 & 1)

static uint32_t gfx_rd32(agx_dev *dev, uint32_t off) { return agx_rd32(dev->os, dev->gfx_base + off); }

/* indirect-path writes are each followed by a read-back, the posted-write flush */
static void gfx_wr32(agx_dev *dev, uint32_t off, uint32_t v)
{
    agx_wr32(dev->os, dev->gfx_base + off, v);
    (void)agx_rd32(dev->os, dev->gfx_base + off);
}

/* Step B.3: enableDynamicFenderGating <kext address> clears FENDER_DYN_GATE bits 2:1
 *  */
static void fender_dyn_gate_enable(agx_dev *dev)
{
    uint32_t v = gfx_rd32(dev, AGX_GFX_FENDER_DYN_GATE);
    gfx_wr32(dev, AGX_GFX_FENDER_DYN_GATE, v & AGX_GFX_FENDER_DYN_GATE_ENABLE_MASK);
}

/* Step D.1: disableDynamicFenderGating <kext address> sets FENDER_DYN_GATE bit 2
 *  */
static void fender_dyn_gate_disable(agx_dev *dev)
{
    uint32_t v = gfx_rd32(dev, AGX_GFX_FENDER_DYN_GATE);
    gfx_wr32(dev, AGX_GFX_FENDER_DYN_GATE, v | AGX_GFX_FENDER_DYN_GATE_DISABLED);
}

/* `agxfw render 19` bit 20 (speed experiment S2d; approved by the maintainer for this one word): the existing disable step above for the length of one
 * timed series, and the restore of the word that was read before it. Nothing else of the power-off path runs. */
uint32_t agx_power_fender_dyn_gate_read(agx_dev *dev) { return gfx_rd32(dev, AGX_GFX_FENDER_DYN_GATE); }
void agx_power_fender_dyn_gate_disable(agx_dev *dev) { fender_dyn_gate_disable(dev); }
void agx_power_fender_dyn_gate_restore(agx_dev *dev, uint32_t saved) { gfx_wr32(dev, AGX_GFX_FENDER_DYN_GATE, saved); }

/* Step C.1 (power-off path, the pre-step of halWaitForFenderPowerGate [PROVEN]):
 * AGXArmFirmware::waitForFirmwarePowerOff <kext address> polls the u32 at +0x10 of the role-0
 * block (fw+0xaa8, the 0x20-byte flag region behind init qword 21 = table 2 entry 15, agx_fwinit_flag_region) until 0, IOSleep(10)
 * between polls, then the same on the role-1 block fw+0xbd8 .
 * The role-1 partner region is 0x20 bytes (table 2 entry 25; "partner size now PROVEN"),
 * so its size is no longer a gap. The second poll stays out because role 1 (gfx1-asc) is not booted here, the 3D/TA/CL
 * submission path goes through role 0 only, so agx_fwinit allocates no role-1 region to poll. */
static agx_status fw_power_off_wait(agx_dev *dev)
{
    const struct agx_fwinit *fw = dev->fw;
    const uint8_t *region = fw ? agx_fwinit_flag_region(fw) : NULL;
    const volatile uint32_t *flag;

    if (!region)
        return AGX_EINVAL;
    flag = (const volatile uint32_t *)(region + 0x10);
    for (unsigned i = 0; i < FW_POWER_OFF_POLL_MAX; i++) {
        if (*flag == 0)
            break;
        agx_udelay(dev->os, FW_POWER_OFF_POLL_US);
    }
    if (*flag != 0) {
        agx_log(dev->os, "agx_power: firmware role-0 power-off flag still %u after %u ms\n", *flag,
                FW_POWER_OFF_POLL_US / 1000u * FW_POWER_OFF_POLL_MAX);
        return AGX_ETIMEDOUT;
    }
    agx_log(dev->os, "agx_power: firmware role-1 power-off block (fw+0xbd8) is 0x20 bytes and its wait is *(u32*)(blk+0x10) != 0; not polled, role 1 is not booted\n");
    return AGX_EUNRESOLVED;
}

static uint32_t ps_actual(uint32_t v) { return (v & AGX_PMGR_PS_ACTUAL_MASK) >> AGX_PMGR_PS_ACTUAL_SHIFT; }

/* The PS actual-level wait as ApplePMGR::waitReg32 <kext address> does it (VR2 Q5 [PROVEN]): poll until a deadline 0x2ee00 mach ticks
 * = 8.0 ms after the start, then read once more. Here the deadline is AGX_PMGR_PS_WAIT_US counted as the sum of the poll step's udelays
 * (AGX_PMGR_PS_WAIT_BOUND polls), then the last read decides. The kext returns silently on a timeout; the driver fails closed with
 * AGX_ETIMEDOUT. level 0xf is the power-on wait, level 0 the power-off wait that
 * halWaitForFenderPowerGate implements. *last = the word of the last read (for the log, no extra read). */
static agx_status ps_wait_actual(agx_dev *dev, uint64_t ps, uint32_t level, uint32_t *last, const char *name)
{
    unsigned bound = AGX_PMGR_PS_WAIT_BOUND, shown = 0;
    uint32_t shown_word = 0;

#if AGX_PWR_ON_WAIT_MS
    if (level == AGX_PMGR_PS_LEVEL_ON)
        bound = (unsigned)(AGX_PWR_ON_WAIT_MS) * 1000u / PS_POLL_US;
#endif
    for (unsigned i = 0; i < bound; i++) {
        *last = agx_rd32(dev->os, ps);
        if (ps_actual(*last) == level)
            return AGX_OK;
#if AGX_PWR_ON_WAIT_MS
        if (level == AGX_PMGR_PS_LEVEL_ON && i % (10000u / PS_POLL_US) == 0 && i != 0) { /* every 10 ms: on a change, and at least every 100 ms */
            unsigned ms = i * PS_POLL_US / 1000u;

            if (*last != shown_word || ms % 100u == 0) {
                agx_log(dev->os, "agx_power: %s PS word 0x%x after %u ms\n", name, *last, ms);
                shown_word = *last;
                shown++;
            }
        }
#endif
        agx_udelay(dev->os, PS_POLL_US);
    }
    (void)name;
    (void)shown;
    (void)shown_word;
    *last = agx_rd32(dev->os, ps);
    return ps_actual(*last) == level ? AGX_OK : AGX_ETIMEDOUT;
}

/* the eight words of the `agxpwr` probe (openboot/src/dbg/dbg_agxpwr.c agxpwr_words[]); the first four are relative to the GPU window, the die words absolute */
void agx_power_dump_words(agx_dev *dev, const char *when, const char *dom)
{
    const uint64_t g = dev->gfx_base;
    const uint64_t pa[8] = {g + AGX_PMGR_PS_OFF_GFX, g + AGX_PMGR_PS_OFF_GPX, g + AGX_PMGR_PS_OFF_AFR, g + 0xe80108u, 0x2380700000ull, 0x2380708000ull, 0x2380710000ull, 0x2300f04000ull};
    uint32_t v[8];

    for (unsigned i = 0; i < 8; i++)
        v[i] = agx_rd32(dev->os, pa[i]);
    agx_log(dev->os, "agx_power: %s %s: ps_gfx decoded " PS_FIELDS_FMT "\n", dom, when, PS_FIELDS(v[0]));
    agx_log(dev->os, "agx_power: %s %s: ps_gfx 0x%x ps_gpx 0x%x ps_afr 0x%x ps_cs 0x%x die_700000 0x%x die_708000 0x%x die_710000 0x%x die_f04000 0x%x\n", dom, when, v[0], v[1], v[2],
            v[3], v[4], v[5], v[6], v[7]);
}

/* Read-only nibble check: the GFX PS word's actual level (bits 7:4) == 0xf. iBoot powers GFX and AFR on with 0x4000f
 * and is INFERRED (high confidence) to leave GFX on at the handoff; one read of 0x2300e80110 settles it
 * ( [INFERRED], :1483-1487 [PROVEN readable with the domain off]). */
bool agx_power_gfx_is_on(agx_dev *dev)
{
    if (!dev || !dev->os)
        return false;
    return ((gfx_rd32(dev, AGX_PMGR_PS_OFF_GFX) & AGX_PMGR_PS_ACTUAL_MASK) >> AGX_PMGR_PS_ACTUAL_SHIFT) == AGX_PMGR_PS_LEVEL_ON;
}

/* Power-up order AFR -> GPX -> GFX, then the two children: ApplePMGR's parent walk for GFX 362 (VR2 Q5 [PROVEN]: the ioreg device
 * record of GFX has w1 = 0x01670168; _getDeviceParentsID returns index 0 = the low u16 at +4 = AFR 360, index 1 = +6 = GPX 359;
 * _updateDeviceStatus (pmgr kext code) recurses into the parents in index order before it appends the device, so the
 * change set is AFR, GPX, GFX). This replaces the earlier GPX-first 21.7 order and
 * closes final-review N-1. Power-down walks the table backward (GFX, then AFR; GPX is left alone).
 *  AFR: iBoot powers it with 0x4000f (:1457 [PROVEN]) and clears it to 0 early in its boot (:1463 [PROVEN bytes]);
 *       the driver rule is (old & 0xfffffcf0) | 0xf (:1516 [PROVEN rule]). Powering it down at teardown rests on the
 *       iBoot clear only [INFERRED].
 *  GPX: written only when its actual level is not 0xf (the common skip rule of agx_power_domain_set); no iBoot
 *       write to it exists, always-on is suspected (:1384-1387, :1515 [INFERRED]). Never powered down here: nothing
 *       in the observation turns it off.
 *  GFX: same rule (:1517 [PROVEN rule]); iBoot clears it to 0 at :1461 and powers it on again later (:1457, :1480).
 *  GFX_ASC (614) / GFX_SGX (616): no PS word, they come up with GFX [INFERRED follow-the-parent, :1403-1405,
 *       :1518-1519]; nothing is written, the observable checks are the RTKit EP0 handshake (agx_rtkit) and a
 *       GPU-window read answering (the chip-info read in the glue). GFX_BUSY (615) is not in the table (:1520). */
const agx_pmgr_domain agx_pmgr_gfx_domains[AGX_PMGR_GFX_DOMAIN_COUNT] = {
    {"AFR", AGX_PMGR_DEV_AFR, AGX_PMGR_PS_OFF_AFR, true, NULL},
    {"GPX", AGX_PMGR_DEV_GPX, AGX_PMGR_PS_OFF_GPX, false, "no iBoot or kernel write to the GPX word in the observation, always-on suspected"},
    {"GFX", AGX_PMGR_DEV_GFX, AGX_PMGR_PS_OFF_GFX, true, NULL},
    {"GFX_ASC", AGX_PMGR_DEV_GFX_ASC, AGX_PMGR_PS_NONE, false, "no PS word, follows the GFX parent"},
    {"GFX_SGX", AGX_PMGR_DEV_GFX_SGX, AGX_PMGR_PS_NONE, false, "no PS word, follows the GFX parent"},
};

/* PS write protocol),
 * auto-PM not requested: new = (old & 0xfffffcf0) | target; target < 0xf also ORs 0x300; write; poll bits 7:4
 * until they equal the target (ps_wait_actual, 8 ms). Bit 18 (0x40000, iBoot's 0x4000f) is not set, see agx_regs.h; the auto-min
 * field (bits 19:16) is kept as read by every write here. Deviations, on the safe side:
 *  - a word already at the level (target and actual equal, busy bits 30/10 clear) is left unwritten whatever
 *    bit 28 says, where the observation early-out also compares bit 28 with the requested auto-PM value. A word iBoot left
 *    at 0x4000f reads actual 0xf and is skipped (the "write only when the actual level is not 0xf" rule,
 *   ). A word whose actual is 0xf but whose target or busy bits differ is
 *    mid-transition and is written.
 *  - power-up with bit 28 set (VR2 Q5 [PROVEN], recon-unk-Q5.md:32-37): an old target field (bits 3:0) of 0xf takes _setPSLevel's
 *    sequence WRITE A = old & 0xeffffcff (0x4e648-0x4e650), wait actual 0xf, WRITE B = (A & 0xfffffcf0) | 0xf (0x4e6dc), wait. No WRITE C:
 *    macOS sets bit 28 again because it requests auto-PM; this driver never does. Any other old target field is the kext's panic block
 *    "Unexpected PS state" (0x4e640-0x4e644): AGX_EUNRESOLVED, nothing written (P-05, maintainer decision, HWQ-A3 shows the live word).
 *  - _setPSLevel's power-gate retention step and its busy-bit clears after the waits (recon-unk-Q5.md steps 7, 10, 11) are not done,
 *    on this path as on the plain one. */
static agx_status ps_write_and_wait(agx_dev *dev, const agx_pmgr_domain *d, uint64_t ps, uint32_t old, uint32_t nw, uint32_t level,
                                    const char *what)
{
    agx_status st;
    uint32_t last = 0;

    agx_log(dev->os, "agx_power: PMGR %s PS word 0x%x -> 0x%x%s\n", d->name, old, nw, what);
#if AGX_PWR_PARENTS
    agx_power_dump_words(dev, "before the write", d->name);
    agx_log(dev->os, "agx_power: PMGR %s word before " PS_FIELDS_FMT ", to write " PS_FIELDS_FMT "\n", d->name, PS_FIELDS(old), PS_FIELDS(nw));
#endif
    agx_wr32(dev->os, ps, nw);
    st = ps_wait_actual(dev, ps, level, &last, d->name);
#if AGX_PWR_PARENTS || AGX_PWR_ON_WAIT_MS
    agx_log(dev->os, "agx_power: PMGR %s PS word before 0x%x, written 0x%x, after 0x%x\n", d->name, old, nw, last);
#endif
#if AGX_PWR_PARENTS
    agx_power_dump_words(dev, "after the write", d->name);
    agx_log(dev->os, "agx_power: PMGR %s word after " PS_FIELDS_FMT "\n", d->name, PS_FIELDS(last));
#endif
    if (st != AGX_OK) {
        agx_log(dev->os, "agx_power: PMGR %s PS word 0x%x did not reach level 0x%x within %u us\n", d->name, last, level,
                (unsigned)(level == AGX_PMGR_PS_LEVEL_ON && AGX_PWR_ON_WAIT_MS ? (unsigned)(AGX_PWR_ON_WAIT_MS) * 1000u : AGX_PMGR_PS_WAIT_US));
    }
    return st;
}

agx_status agx_power_domain_set(agx_dev *dev, const agx_pmgr_domain *d, bool on)
{
    const uint32_t level = on ? AGX_PMGR_PS_LEVEL_ON : AGX_PMGR_PS_LEVEL_OFF;
    uint64_t ps;
    uint32_t old, nw, a;
    agx_status st;

    if (!dev || !dev->os || !d)
        return AGX_EINVAL;
    if (d->ps_off == AGX_PMGR_PS_NONE || (!on && !d->power_down)) {
        agx_log(dev->os, "agx_power: PMGR %s (dev %u) %s: nothing written: %s\n", d->name, d->device_id,
                on ? "power-up" : "power-down", d->note ? d->note : "none");
        return AGX_OK;
    }

    ps = dev->gfx_base + d->ps_off;
    old = agx_rd32(dev->os, ps);
    if ((old & AGX_PMGR_PS_TARGET_MASK) == level &&
        ((old & AGX_PMGR_PS_ACTUAL_MASK) >> AGX_PMGR_PS_ACTUAL_SHIFT) == level && (old & AGX_PMGR_PS_BUSY_MASK) == 0)
        return AGX_OK;
    if (on && (old & AGX_PMGR_PS_AUTO_PM)) {
        if ((old & AGX_PMGR_PS_TARGET_MASK) != AGX_PMGR_PS_LEVEL_ON) {
            agx_log(dev->os, "agx_power: PMGR %s PS word 0x%x has auto-PM bit 28 set with target 0x%x: macOS panics on this state (Unexpected PS state), maintainer decision; not written (P-05, HWQ-A3)\n",
                    d->name, old, old & AGX_PMGR_PS_TARGET_MASK);
            return AGX_EUNRESOLVED;
        }
        /* WRITE A clears bit 28 and bits 9:8 and keeps the target 0xf; WRITE B is the plain rule applied to A */
        a = old & AGX_PMGR_PS_CLEAR_AUTO_PM;
        st = ps_write_and_wait(dev, d, ps, old, a, AGX_PMGR_PS_LEVEL_ON, " (bit 28 cleared, WRITE A)");
        if (st != AGX_OK)
            return st;
        return ps_write_and_wait(dev, d, ps, a, (a & AGX_PMGR_PS_WRITE_KEEP) | AGX_PMGR_PS_LEVEL_ON, AGX_PMGR_PS_LEVEL_ON, " (WRITE B)");
    }

#if AGX_PWR_ON_DIS10
    if (on && d->device_id == AGX_PMGR_DEV_GFX) {
        /* 5(b)3: DEV_DISABLE first, read back (macOS waits for bit 11 to read 0 before its reset pulse, observation :40, :74), then the target write with bits 11 and 10 as read */
        uint32_t w1 = old | PS_B10, rb;

        agx_wr32(dev->os, ps, w1);
        rb = agx_rd32(dev->os, ps);
        agx_log(dev->os, "agx_power: GFX DEV_DISABLE step: wrote 0x%x, read 0x%x, bit 11 %s " PS_FIELDS_FMT "\n", w1, rb, (rb & PS_B11) ? "still set" : "clear", PS_FIELDS(rb));
        old = rb;
    }
#endif
    nw = (old & AGX_PMGR_PS_WRITE_KEEP) | level;
    if (!on && !AGX_PWR_OFF_NORET)
        nw |= AGX_PMGR_PS_RETENTION;
#if AGX_PWR_ON_CLR11
    if (on && d->device_id == AGX_PMGR_DEV_GFX)
        nw &= ~PS_B11; /* 5(b)2 */
#endif
    st = ps_write_and_wait(dev, d, ps, old, nw, level, "");
#if AGX_PWR_ON_DIS10
    if (on && st == AGX_OK && d->device_id == AGX_PMGR_DEV_GFX) {
        uint32_t cur = agx_rd32(dev->os, ps), w2 = cur & ~PS_B10;

        if (cur & PS_B10) { /* the reset-hold is released as m1n1's pulse ends (pmgr.c:314) */
            agx_wr32(dev->os, ps, w2);
            agx_log(dev->os, "agx_power: GFX DEV_DISABLE released: wrote 0x%x, read 0x%x\n", w2, agx_rd32(dev->os, ps));
        }
    }
#endif
#if AGX_PWR_PARENTS || AGX_PWR_OFF_NORET
    if (!on && d->device_id == AGX_PMGR_DEV_GFX) { /* 5(a)3: does bit 11 ever clear, do 9:8 ever become 3, does 0x2300f04000 drop */
        static const unsigned ms[5] = {0, 1, 10, 100, 1000};
        unsigned t = 0;

        for (unsigned i = 0; i < 5; i++) {
            if (ms[i] > t) {
                agx_udelay(dev->os, (ms[i] - t) * 1000u);
                t = ms[i];
            }
            agx_log(dev->os, "agx_power: GFX off time series %u ms: ps_gfx 0x%x die_f04000 0x%x\n", ms[i], agx_rd32(dev->os, ps), agx_rd32(dev->os, PS_DIE_F04000));
        }
    }
#endif
    return st;
}

/* Task E, the task notes 5(c): the PMGR reset pulse on the GFX PS word, the only reset our documents give for the two GFX ASCs (gfx-asc 614 and gfx1-asc 657 are virtual devices without a PS word of
 * their own, section 4; never pulse them: pmgr.c's lookup of a virtual device computes the MCPU0_0 word). variant 1 = the m1n1 pulse of openboot/src/pmgr.c:293-317 (its device-reset function) with the 9:8
 * clear of 5(c)2 in front: clear 9:8; set bit 10 (DEV_DISABLE); set bit 31 (RESET); 10 us; clear bit 31; clear bit 10. variant 2 = macOS' longer _setPSReset sequence, 5(c)3 :
 * clear 9:8; set 10; poll bit 11 == 0; set 31|10; poll bit 31 == 1; delay; clear 31; poll bit 31 == 0; clear 10; every poll bounded by 100 ms. Every write is read-modify-write from the word just read
 * (set32 / clear32 of pmgr.c) and is followed by a read-back that is printed. The domain must be active (actual 0xf; pmgr.c:304 refuses otherwise). Verdict: actual still 0xf and bit 11 clear at the end. */
#define PULSE_POLL_BOUND_US 100000u
static uint32_t pulse_step(agx_dev *dev, uint64_t ps, unsigned *k, uint32_t set, uint32_t clr)
{
    uint32_t v = agx_rd32(dev->os, ps), nw = (v | set) & ~clr, rb;

    agx_wr32(dev->os, ps, nw);
    rb = agx_rd32(dev->os, ps);
    agx_log(dev->os, "agx_power: GFX reset pulse step %u: wrote 0x%x, read 0x%x\n", ++*k, nw, rb);
    return rb;
}

static _Bool pulse_poll(agx_dev *dev, uint64_t ps, uint32_t bit, _Bool want_set, uint32_t *w)
{
    for (uint32_t t = 0; t < PULSE_POLL_BOUND_US; t += PS_POLL_US) {
        *w = agx_rd32(dev->os, ps);
        if (((*w & bit) != 0) == want_set) {
            agx_log(dev->os, "agx_power: GFX reset pulse poll bit %u == %u: reached after %u us, word 0x%x\n", (bit == PS_B11) ? 11u : 31u, want_set, t, *w);
            return true;
        }
        agx_udelay(dev->os, PS_POLL_US);
    }
    *w = agx_rd32(dev->os, ps);
    agx_log(dev->os, "agx_power: GFX reset pulse poll bit %u == %u: bound of %u us hit, word 0x%x\n", (bit == PS_B11) ? 11u : 31u, want_set, PULSE_POLL_BOUND_US, *w);
    return false;
}

agx_status agx_power_gfx_reset_pulse(agx_dev *dev, unsigned variant)
{
    const uint64_t ps = dev ? dev->gfx_base + AGX_PMGR_PS_OFF_GFX : 0;
    uint32_t w, rb;
    unsigned k = 0;
    _Bool ok = true;

    if (!dev || !dev->os || (variant != 1 && variant != 2))
        return AGX_EINVAL;
    w = agx_rd32(dev->os, ps);
    agx_log(dev->os, "agx_power: GFX reset pulse (variant %u) starts at 0x%x " PS_FIELDS_FMT "\n", variant, w, PS_FIELDS(w));
    if (((w & AGX_PMGR_PS_ACTUAL_MASK) >> AGX_PMGR_PS_ACTUAL_SHIFT) != AGX_PMGR_PS_LEVEL_ON) {
        agx_log(dev->os, "agx_power: GFX reset pulse refused: actual level 0x%x is not 0xf (pmgr.c:304 will not reset a disabled device); nothing written\n", (w >> 4) & 0xf);
        return AGX_EPOLICY;
    }
    (void)pulse_step(dev, ps, &k, 0, AGX_PMGR_PS_RETENTION); /* clear 9:8 */
    (void)pulse_step(dev, ps, &k, PS_B10, 0);                /* DEV_DISABLE */
    if (variant == 2) {
        if (!pulse_poll(dev, ps, PS_B11, false, &rb))
            ok = false;
        else {
            (void)pulse_step(dev, ps, &k, PS_B31 | PS_B10, 0); /* RESET | DEV_DISABLE */
            if (!pulse_poll(dev, ps, PS_B31, true, &rb))
                ok = false;
        }
        if (ok) {
            agx_udelay(dev->os, 10u); /* "delay": the 10 us of the m1n1 pulse (pmgr.c:312) */
            (void)pulse_step(dev, ps, &k, 0, PS_B31);
            if (!pulse_poll(dev, ps, PS_B31, false, &rb))
                ok = false;
        } else {
            (void)pulse_step(dev, ps, &k, 0, PS_B31); /* a bound was hit: do not leave RESET / DEV_DISABLE set */
        }
        (void)pulse_step(dev, ps, &k, 0, PS_B10);
    } else {
        (void)pulse_step(dev, ps, &k, PS_B31, 0);
        agx_udelay(dev->os, 10u); /* pmgr.c:312 udelay(10) */
        (void)pulse_step(dev, ps, &k, 0, PS_B31);
        (void)pulse_step(dev, ps, &k, 0, PS_B10);
    }
    rb = agx_rd32(dev->os, ps);
    ok = ok && ((rb & AGX_PMGR_PS_ACTUAL_MASK) >> AGX_PMGR_PS_ACTUAL_SHIFT) == AGX_PMGR_PS_LEVEL_ON && !(rb & PS_B11);
    agx_log(dev->os, "agx_power: GFX reset pulse ends at 0x%x " PS_FIELDS_FMT ": %s\n", rb, PS_FIELDS(rb), ok ? "OK (actual 0xf, bit 11 clear)" : "NOT OK");
    return ok ? AGX_OK : AGX_EIO;
}

agx_status agx_power_domains_apply(agx_dev *dev, const agx_pmgr_domain *tbl, size_t n, bool on)
{
    if (!dev || !dev->os || !tbl)
        return AGX_EINVAL;
    for (size_t i = 0; i < n; i++) {
        agx_status st = agx_power_domain_set(dev, &tbl[on ? i : n - 1 - i], on);
        if (st != AGX_OK)
            return st;
    }
    return AGX_OK;
}

agx_status agx_power_domains_on(agx_dev *dev)
{
#if AGX_PWR_ON_ORDER == 1
    /* GPX, AFR, GFX, then the two children: the 21.7 order that the comments above name */
    static const unsigned order[AGX_PMGR_GFX_DOMAIN_COUNT] = {1, 0, 2, 3, 4};

    if (!dev || !dev->os)
        return AGX_EINVAL;
    for (unsigned i = 0; i < AGX_PMGR_GFX_DOMAIN_COUNT; i++) {
        agx_status st = agx_power_domain_set(dev, &agx_pmgr_gfx_domains[order[i]], true);

        if (st != AGX_OK)
            return st;
    }
    return AGX_OK;
#else
    return agx_power_domains_apply(dev, agx_pmgr_gfx_domains, AGX_PMGR_GFX_DOMAIN_COUNT, true);
#endif
}

/* reverse order: the no-PS-word children (no-ops) first, then GFX, AFR; GPX is left alone (power_down false) */
agx_status agx_power_domains_off(agx_dev *dev)
{
    return agx_power_domains_apply(dev, agx_pmgr_gfx_domains, AGX_PMGR_GFX_DOMAIN_COUNT, false);
}

/* Step B.1 (on) / D.2 (off): the sgx nub's clock gate and power gate, the one IODelay after them (K-24, CLOSED by observation
 * the observed behaviour section 26, request mcp-20261109-044941-agxkmd-sgx-gates-ps-20261109; 26.x below = that section).
 *
 * What the two calls are [PROVEN names, 24.1 N1/N2; bodies PROVEN bytes, 26.2]: the probe's _gSharedProbeConfig is the AppleARMIODevice nub
 * arm-io/sgx; its virtuals +0x8a8 / +0x8b0 (slots 277 / 278) are AppleARMIODevice::enableDeviceClock(on, index) <kext address> and
 * enableDevicePower(on, status, index) <kext address>. Both forward to the arm-io provider's slots 277 / 278 with the gate id read from
 * the sgx node's clock-gates / power-gates array at `index`; index 0 = 0x268 = PMGR device 616 (GFX_SGX); 0x267 (device 615, GFX_BUSY) is
 * the array's second entry and these call shapes never name it. The provider is AppleSoCIO (system KC, body not in any dump, 26.5
 * item 1); the chain below it is proven from the ApplePMGR side (26.2):
 *  - clock gate = ApplePMGRFunctionClockGate::callFunction <kext address> -> ApplePMGR::_enableDevice(0x268, on, 0, 0). Device 616 has
 *    NO PS word of its own: its ADT record has flag byte 0x10, and bit 4 makes _syncDeviceStatusChange (<kext address>) skip the device
 *    for the own-PS read and write (26.1). Its ps_ref is 0, which decodes to 0x280600000 only because ps-groups[0] = {map 0, base 0}: a
 *    placeholder artefact, the PS word of MCPU0_0 (CPU core 0), never a GPU register. THIS DRIVER NEVER WRITES, OR READS, 0x280600000.
 *    What _enableDevice(616, 1) does is the parent recursion of _updateDeviceStatus <kext address> (parents are updated before the
 *    device is appended to the change list): the change set is {AFR 360, GPX 359, GFX 362} and 616 itself is dropped by the bit-4 skip.
 *    Each parent word is written only if its actual nibble (bits 7:4) is not already the target (_setPSLevel early-return, 26.3 [PROVEN
 *    in the static analysis]): (old & 0xfffffcf0) | 0xf, then the bits-7:4 poll. 615 has no parent, so _enableDevice(615) is an empty change
 *    set: zero writes.
 *  - power gate = ApplePMGRFunctionPowerGate::callFunction <kext address> = ApplePMGR::_wasDeviceDisabled(0x268, NULL): a status
 *    QUERY, the `on` argument is dropped, no register write (26.2). It is a no-op here and the code does not even run the query.
 *
 * Order and the order of the two parent writes [26.3]: the kext lists the change set as AFR, GPX, GFX (26.1). A bare-metal port cannot rely
 * on iBoot's ON handoff (0x4000f), so 26.3 recommends running the domain step first (agx_power_domains_on, now in ApplePMGR's own parent
 * order AFR, GPX, GFX, VR2 Q5 [PROVEN]; 26.3 named the 21.7 order GPX, AFR, GFX), then this toggle, then touching the rest of the GPU
 * windows. That is the order used here. It keeps "no GPU write before the gates" true: at the
 * macOS runtime the island is already on and every _setPSLevel early-returns, so the toggle is a write-if-needed no-op, and after the domain
 * step the same holds here. Because the domain step has just brought AFR and GPX to 0xf and waited for them, only the GFX word, the one
 * the clock-gate call finally lands on, is re-checked: if its actual nibble is not 0xf it is rewritten through agx_power_domain_set (same
 * rule, same poll), otherwise nothing is written. Whether to also re-check AFR/GPX is not asked of this port by 26.3 and is not done.
 *
 * Delay [26.3, bytes 0x8b748d4-0x8b74944, supersedes 24.1 N3]: ONE IODelay(10) after BOTH calls on enable, none on disable (the probe
 * teardown 0x8b7430c body is vt[278](0,0,0) then vt[277](0,0), no delay; the Fender enable path 0x8bb755c is both calls then one
 * IODelay(10), matching 18.6 step B.1). The kext gates the step with a first-enable flag and a feature bit (ca53510 bit 7, ca53519 bit 0, 18.6);
 * a port has neither and runs it on every power-on.
 *
 * Off [26.3]: power(0,0,0) is the same query, clock(0) is _enableDevice(616, off). The observation does not show what the off-side change set writes
 * (26.2 documents the enable recursion only); the port powers GFX and AFR down explicitly in agx_power_domains_off, so this step writes
 * nothing and waits for nothing. UNRESOLVED: whether _enableDevice(616, 0) would also drop the parent words itself. */
#define SGX_TOGGLE_DELAY_US 10u /* IODelay(10) after both calls [PROVEN bytes] */

static const agx_pmgr_domain *gfx_domain(void)
{
    for (unsigned i = 0; i < AGX_PMGR_GFX_DOMAIN_COUNT; i++)
        if (agx_pmgr_gfx_domains[i].device_id == AGX_PMGR_DEV_GFX)
            return &agx_pmgr_gfx_domains[i];
    return NULL;
}

agx_status agx_power_sgx_toggle(agx_dev *dev, bool on)
{
    const agx_pmgr_domain *gfx = gfx_domain();
    agx_status st;

    if (!dev || !dev->os || !gfx)
        return AGX_EINVAL;
    if (!on) {
        agx_log(dev->os, "agx_power: sgx off gate step: no register write, no delay\n");
        return AGX_OK;
    }
    /* enableDeviceClock(1, 0): _enableDevice(616, 1) = the GFX word, only if its actual nibble is not 0xf */
    if (!agx_power_gfx_is_on(dev)) {
        agx_log(dev->os, "agx_power: sgx on gate step: GFX PS word actual level is not 0xf, rewriting it\n");
        st = agx_power_domain_set(dev, gfx, true);
        if (st != AGX_OK)
            return st;
    }
    /* enableDevicePower(1, 0, NULL): _wasDeviceDisabled(0x268, NULL), a query with no effect: nothing to do (26.2) */
    agx_udelay(dev->os, SGX_TOGGLE_DELAY_US);
    return AGX_OK;
}

/* Order per [PROVEN order] up to the point the platform layer takes over, with the position of
 * the sgx toggle as recommends for a bare-metal port: refcount 0->1 -> PMGR domains AFR, GPX, GFX (ApplePMGR's parent walk,
 * VR2 Q5; not in the AGX kext) -> the sgx clock + power gate step and its one IODelay(10) (agx_power_sgx_toggle) -> dynamic gating enabled. The firmware drain wait
 * and the Fender gate poll that used to close this function are the power-OFF wait: polling
 * the GFX PS nibble for 0 after it was just driven to 0xf never exits, so they live in agx_power_off. Power-on ends on the 0xf wait inside the
 * domain step and the toggle.
 *
 * GPU accesses in order: only the three PS words (AFR 0xe80100, GPX 0xe80000, GFX 0xe80110: the PMGR's own register island, readable and writable
 * with the GFX domain off) up to and including the toggle's delay; FENDER_DYN_GATE (0xd06030, the Fender window) only after it. */
agx_status agx_power_on(agx_dev *dev)
{
    agx_status st;

    if (!dev || !dev->os)
        return AGX_EINVAL;

    /* Step A: AGXArmFirmware::setFenderPowerEnabled(true) increments the refcount fw+0x1978 and continues only
     * on 0->1; software bookkeeping with one caller here, so this call is that edge. */

    /* PMGR domains AFR -> GPX -> GFX (ApplePMGR's parent walk for GFX 362, VR2 Q5 [PROVEN]; the kext's change set for device 616 lists
     * the same order, 26.1): each is read first and written only when its actual level is not 0xf, then waited on for 0xf (8 ms each).
     * GFX_ASC / GFX_SGX have no PS word and come up with GFX (26.1, PROVEN by the record flag bit 4). */
    st = agx_power_domains_on(dev);
    if (st != AGX_OK)
        return st;

    /* Step B.1: the sgx nub's clock gate (parent recursion, here a GFX re-check) and power gate (a query, no-op), then one IODelay(10).
     * K-24 is closed by, see agx_power_sgx_toggle. Nothing is ever written to the 0x280600000 placeholder. */
    st = agx_power_sgx_toggle(dev, true);
    if (st != AGX_OK)
        return st;

    /* Step B.2: Fender object byte +8 = 1, the "powered" flag; software only. */

    /* Step B.3: dynamic gating enabled. Only after the toggle is the rest of the 0x2300000000 window touched (here, and the chip info
     * read in the glue). */
    fender_dyn_gate_enable(dev);
    return AGX_OK;
}

/* Reverse of power-on with dynamic gating disabled first .
 * The firmware has already been asked to power down (opcode 10, see agx_power.h). */
agx_status agx_power_off(agx_dev *dev)
{
    agx_status st;

    if (!dev || !dev->os)
        return AGX_EINVAL;
    if (!dev->power_off_allowed) {
        agx_log(dev->os, "agx_power: power-off refused by policy (Ruling D-6)\n");
        return AGX_EPOLICY;
    }

    fender_dyn_gate_disable(dev);

    /* Step D.2: sgx gate off, enableDevicePower(0,0,0) then enableDeviceClock(0,0): no register write and no delay
     * (the probe teardown has none, 26.3 [PROVEN bytes]). */
    st = agx_power_sgx_toggle(dev, false);
    if (st != AGX_OK)
        return st;

    /* Step D.3: Fender byte +8 = 0 and refcount 1->0; software only. */

    /* Step C.1: the firmware drain, then the PMGR domains down in reverse order. Driving the GFX word to 0 and
     * polling its actual nibble for 0 is the wait halWaitForFenderPowerGate performs; the
     * kext's own poll would be a second read of the same word with the same condition and bound. The position of
     * these steps inside the power-down is INFERRED (the vtable caller is unlocated).
     * fw_power_off_wait still returns AGX_EUNRESOLVED after the role-0 poll (role-1 block), so the domain-off below is not reached
     * when a firmware object exists. */
    st = fw_power_off_wait(dev);
    if (st != AGX_OK)
        return st;
    return agx_power_domains_off(dev);
}

/* Task E: the power-off of `agxfw stop` full mode, for a firmware the HOST has already halted. It is
 * agx_power_off with one difference: the firmware drain wait (fw_power_off_wait: poll the role-0 flag word until 0, then the unresolved role-1
 * block) asks a RUNNING firmware to finish its power-down work; the ASCs are halted here (both CPU_CONTROL RUN bits read back clear), so there is
 * nobody to wait for and the wait is not run. Everything else is the existing sequence in the existing order: dynamic Fender gating disabled,
 * the sgx gate off step, the PMGR domains GFX then AFR down (agx_power_domains_off; GPX left alone). The policy refusal of agx_power_off (Ruling
 * D-6) is kept: dev->power_off_allowed must be set by the caller for this call only. Not callable on a GPU whose ASCs may still run. */
agx_status agx_power_off_stopped(agx_dev *dev)
{
    agx_status st;

    if (!dev || !dev->os)
        return AGX_EINVAL;
    if (!dev->power_off_allowed) {
        agx_log(dev->os, "agx_power: power-off refused by policy (Ruling D-6)\n");
        return AGX_EPOLICY;
    }
    fender_dyn_gate_disable(dev);
    st = agx_power_sgx_toggle(dev, false);
    if (st != AGX_OK)
        return st;
    return agx_power_domains_off(dev);
}
