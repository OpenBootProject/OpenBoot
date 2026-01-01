/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* AGX_GUEST=1: the launch gate for handing the Apple GPU to the Windows guest (task H, DESIGN.md sections 4, 6, 7). Pure: no MMIO,
 * no globals, no print, no memory functions. Inputs are plain structs, the output is a verdict code, the two offending ranges and a
 * rule name; the caller (uefi_launch.c under AGX_GUEST) collects the inputs, prints the text agx_guest_gate_format builds, and refuses
 * the launch on a refusal. The same file holds two more pure decisions of the task: who takes a physical IRQ when the USB pass-through
 * table is empty (gap 3), and the stage-2 self-check over a walk callback (design 7, check 2).
 *
 * The six rules, in this order (the first that fails names the verdict):
 *   1 fw-boot     `agxfw boot` ran in this boot: the monitor owns the GPU, there is no guest in the same boot.
 *   2 node        the GPU0 node prerequisites are missing: not an EL1 (vGIC) launch, no AGX record, vGIC window not at the IPA the node
 *                 and the MADT build assume, a forwarder INTID outside the vGIC SPI range.
 *   3 overlap     the GPU window or a gfx region overlaps a range stage 2 hides or protects (hidden[]). A wrapping range is refused too.
 *   4 partial     a gfx region only partly claims a carve-out entry of the deny set (carve[]): a whole entry inside a region is the claim
 *                 el2_agx_map allows, an entry that sticks out of the region, or a region that sticks out of the entry, is refused.
 *   5 power       the power step of section 4 failed. With power NOT_RUN the gate returns AGX_GATE_NEED_POWER once rules 1-4 pass: the
 *                 caller runs the step and calls again.
 *   6 disk-write  the image can write to the disk and the maintainer switch (AGX_GUEST_DISK_OK) is not set. The GPU has no IOMMU: a guest that
 *                 drives it can make the GPU read or write any physical page, past the disk write guard (design 7, gap 9).
 * A zero-size range is absent: it overlaps nothing (as agx_plan_reserve). Touching ranges do not overlap. */

#ifndef AGX_GUEST_H
#define AGX_GUEST_H

#include "types.h"
#include "agx_reserve.h" /* struct agx_range: the planner's, the allow list's and the gate's range are one type */

/* {base, size, name}: the gate's range IS struct agx_range (agx_reserve.h), so the lists the launch already holds (the plan, el2_agx_blockers) go in without a copy. */
#define agx_gate_range agx_range

enum agx_gate_power {
    AGX_GATE_PWR_NOT_RUN = 0, /* the power step has not run yet */
    AGX_GATE_PWR_OK,          /* it ran and GFX reports active (agxpwr end AGXPWR_DONE) */
    AGX_GATE_PWR_FAILED,      /* it ran and stopped, or GFX does not report active */
};

/* rule 2 inputs, one bit each (all must be set) */
#define AGX_GATE_NODE_EL1      0x1u /* the launch is an EL1 launch: the vGIC the node's interrupts live in exists */
#define AGX_GATE_NODE_RECORD   0x2u /* the launch produces the type-18 AGX record (EDK2_HANDOFF_LAYOUT_AGX) */
#define AGX_GATE_NODE_VGIC_IPA 0x4u /* the vGIC window is at the IPA the MADT build assumes (0x1F000000000) */
#define AGX_GATE_NODE_INTIDS   0x8u /* every forwarder INTID is a vGIC SPI the model has */
#define AGX_GATE_NODE_ALL      0xfu

struct agx_gate_in {
    bool fw_boot_attempted; /* rule 1 */
    u32 node_flags;         /* rule 2: AGX_GATE_NODE_* */
    struct agx_gate_range window;               /* rule 3: the GPU window (a zero size is absent) */
    const struct agx_gate_range *region;        /* rules 3, 4: the gfx regions the launch vouches for */
    u32 nregion;
    const struct agx_gate_range *hidden;        /* rule 3: ranges stage 2 hides or protects: TZ and bands, DCP pool, ANS, SART, USB DART and table, RAM media, EL2 image and heap */
    u32 nhidden;
    const struct agx_gate_range *carve;         /* rule 4: the deny set's carve-out entries a region may claim whole */
    u32 ncarve;
    enum agx_gate_power power;                  /* rule 5 */
    u32 power_end;                              /* the agxpwr end code, for the text only */
    bool disk_write;                            /* rule 6: the image can write to the disk */
    bool disk_ok;                               /* rule 6: the maintainer switch AGX_GUEST_DISK_OK */
};

enum agx_gate_verdict {
    AGX_GATE_ALLOW = 0,
    AGX_GATE_NEED_POWER,   /* not a refusal: rules 1-4 hold, the power step has not run */
    AGX_GATE_R1_FWBOOT,
    AGX_GATE_R2_NODE,
    AGX_GATE_R3_OVERLAP,
    AGX_GATE_R3_RANGE,     /* rule 3's input check: a range that wraps past 2^64 */
    AGX_GATE_R4_PARTIAL,
    AGX_GATE_R5_POWER,
    AGX_GATE_R6_DISK,
    AGX_GATE_BAD_INPUT,    /* a NULL pointer with a nonzero count, or a NULL in / out */
};

struct agx_gate_out {
    int verdict;
    struct agx_gate_range a, b; /* the offending ranges (R3_OVERLAP: a = gpu range, b = hidden range; R4: a = region, b = carve entry; R3_RANGE: a) */
    const char *rule;           /* "fw-boot" "node" "overlap" "range" "partial" "power" "disk-write" "input"; "" for ALLOW / NEED_POWER */
    u32 node_missing;           /* R2: the AGX_GATE_NODE_* bits that are not set */
};

/* The verdict. out is always filled. */
int agx_guest_gate(const struct agx_gate_in *in, struct agx_gate_out *out);

/* The console text: one line per input and the verdict line last, every line starting `agx guest gate: `, each ended by a newline,
 * `agx guest gate: ALLOW ...` or `agx guest gate: REFUSED: <rule>: ...` (NEED_POWER prints `agx guest gate: pending power step`).
 * Fills buf (NUL-terminated, truncated at cap - 1), returns the length. */
u32 agx_guest_gate_format(const struct agx_gate_in *in, const struct agx_gate_out *out, char *buf, u32 cap);

/* ---- gap 3: who takes a physical IRQ (el2_guest_irq) ----
 * The AIC event is read exactly once per interrupt, by whoever goes first. usbpt_compiled: the USBPT forwarder is in the image;
 * usb_empty: its table has no row (no port passed); guest: AGX_GUEST is set; gpu_table: the GPU forwarder table is installed;
 * owner: whose row the event belongs to (known only after the read; AGX_OWNER_NONE: in no row). */
enum agx_owner { AGX_OWNER_NONE, AGX_OWNER_USB, AGX_OWNER_GPU };
enum agx_take_who { AGX_TAKE_NOBODY, AGX_TAKE_USB, AGX_TAKE_GPU };
struct agx_take_in {
    bool usbpt_compiled, usb_empty, guest, gpu_table;
    int owner;
};
struct agx_take_out {
    int who;        /* enum agx_take_who: who raises the vGIC line; NOBODY: the event is not a forwarded row, the caller's unchanged path runs */
    u32 aic_reads;  /* AIC IACK reads this interrupt costs (0 or 1, never 2) */
};
void agx_guest_take_plan(const struct agx_take_in *in, struct agx_take_out *out);
/* The entry decision el2_usbpt_irq_take makes with an empty table: true = fall through to the GPU take (which reads once), false = return
 * at once with no read (today's behaviour). Equal to agx_guest_take_plan's choice. */
bool agx_guest_usb_empty_offers_gpu(bool guest);

/* ---- design 7 check 2: the built stage-2 tables hide a set of ranges ----
 * mapped(ctx, ipa) reports whether the tables translate that IPA (el2_s2_ipa_mapped). Every 4 KiB page of every non-empty range is asked.
 * Returns 0 when none is mapped; the number of the first range with a mapped page + 1 otherwise, *ipa set to that page. -1: a NULL
 * argument or a range that wraps; *ipa is the base of the bad range then (0 for NULL). A zero-size range is skipped. */
typedef bool (*agx_s2_mapped_fn)(void *ctx, u64 ipa);
int agx_guest_s2_selfcheck(const struct agx_gate_range *r, u32 n, agx_s2_mapped_fn mapped, void *ctx, u64 *ipa);

/* ---- the guest reset policy (task H, hardware-session decision 2026-11-22: "a guest reset or a driver reload means a reset of the whole machine") ----
 * The GPU cannot be stopped and started again inside one boot (task E, parked), so once the guest owns it (the gate allowed the launch) a guest request to restart must never
 * leave the machine in "guest restarted, GPU still live". What the monitor does with each request today, and what the policy adds (EL2 code: psci_plat.c, el2_guest.c):
 *   SYSTEM_RESET   psci_plat_system_reset: the other vCPUs are halted, flush_and_reboot() = the WDT reset of the whole machine. Already a full machine reset: the policy adds only the line.
 *   SYSTEM_OFF     psci_plat_system_off: the shutdown panel and a park, no restart of anything (there is no power-off primitive in the monitor). Unchanged; the policy adds only the line.
 *   SYSTEM_RESET2  not implemented: psci_dispatch answers NOT_SUPPORTED and the guest continues (UEFI / Windows then use SYSTEM_RESET). Unchanged; the policy adds only the line.
 *   a guest crash  el2_fatal: panel, then flush_and_reboot(): a full machine reset too (with GUEST_RESET_HOLD=1 a debug build parks instead of resetting; nothing restarts the guest).
 * The decision is pure so the table is host-tested; with the guest NOT owning the GPU no line is printed and nothing changes. */
#define AGX_GRESET_REQ_NONE   0 /* the same numbers as enum guest_reset_kind in guest_reset.h (a host test pins that) */
#define AGX_GRESET_REQ_RESET  1
#define AGX_GRESET_REQ_RESET2 2
#define AGX_GRESET_REQ_OFF    3
enum agx_guest_reset_act {
    AGX_GRESET_ACT_UNCHANGED = 0, /* the policy does not apply (not a reset request, or the guest does not own the GPU): no line */
    AGX_GRESET_ACT_MACHINE_RESET, /* SYSTEM_RESET of an owning guest: the whole machine resets through the monitor's existing path (psci_plat_system_reset) */
    AGX_GRESET_ACT_OFF_PARK,      /* SYSTEM_OFF (name kept): a guest that owns the GPU gets the whole-machine reset, never a park with the GPU live; the machine never goes back to the guest */
    AGX_GRESET_ACT_RESET2_REFUSED /* SYSTEM_RESET2: NOT_SUPPORTED as today, the guest keeps running and decides; nothing restarts */
};
int agx_guest_reset_decide(int req, bool guest_owns_gpu);
/* the one console line of an action, newline included; "" for UNCHANGED */
const char *agx_guest_reset_line(int act);

#endif
