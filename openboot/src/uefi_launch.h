/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef OPENBOOT_UEFI_LAUNCH_H
#define OPENBOOT_UEFI_LAUNCH_H

#include "ob_layout.h"
#include "types.h"

/* Bring-up placement: what 0 selects in the mailbox commands, the Boot UI and the boot policy's auto-boot is OB_FD_BASE, the base the FD package
 * header of this image names (ob_layout_resolve reads it at the start of the boot; device-config phase 0, A5). UEFI_FD_BASE_DEFAULT is what is
 * left of the old constant: the FALLBACK when the image carries no readable package header (ob_layout.fd_source says which was used), the value
 * tools/hw-run and the host tests compare the header's base against, and the M5 Pro's own base. */
#define UEFI_FD_BASE_DEFAULT 0x10110000000ULL /* the start of the 41 GiB of free RAM the M5 Pro's /chosen/carveout-memory-map
                                               * leaves above 0x10100000000 (last carveout below it ends at 0x1010e274000);
                                               * 256 MiB aligned. uefi/OpenBootPkg/OpenBootPkg.dsc and uefi/build.sh use the same base. */
/* The first placement, inside iBoot's load island (carveout region-id-45), above the m1n1 heap (limit 0x10010f90000). It is the
 * only base with hardware evidence for a window the carveout map does not cover, and so the only one that gets UEFI_WINDOW_SIZE. */
#define UEFI_FD_BASE_LEGACY  0x10020000000ULL
#define UEFI_FD_SIZE_DEFAULT 0x800000ULL
#define UEFI_FV_BASE_DEFAULT (UEFI_FD_BASE_DEFAULT + 0x20000)
#define UEFI_FV_OFF_DEFAULT  0x20000ULL /* the FV's offset inside the FD (OpenBootPkg.fdf; the package header's fv_off) */
#define OB_FV_BASE           (OB_FD_BASE + UEFI_FV_OFF_DEFAULT)
#define UEFI_FV_SIZE_DEFAULT 0x7e0000ULL
#define UEFI_WINDOW_SIZE     0x40000000ULL /* SystemMemory handed to UEFI at UEFI_FD_BASE_LEGACY: 1 GiB. An FD in free RAM (outside iBoot's carveout map) gets the RAM up to the next carveout instead: uefi_window_size */
#define UEFI_WINDOW_MIN      0x10000000ULL /* a derived window below this is refused: the FD, the PEI heap and Windows Setup do not fit */

struct usbpt_range;
/* Every range OpenBoot's EL2 runs from or keeps (el2_state and the image, the debug and lifeline regions, the heap, the stage-2 pool, the vCPU
 * block, the USB DART table): the one list el2_clear_of_window checks against the guest's window and the USBPT table's holes are built from. The
 * count (at most max), or -1 for more. The _named form also fills a static name per entry. Valid after uefi_prepare has run (the window base is its). */
int el2_owned_ranges(struct usbpt_range *out, u32 max);
int el2_owned_ranges_named(struct usbpt_range *out, const char **names, u32 max);

/* uefi_prepare returns -EL2_OVERLAP when mode 1 would give UEFI memory OpenBoot's EL2 needs. */
#define EL2_OVERLAP 6
/* uefi_launch returns -EL2_NATIVE_WITHDRAW when the debug core did not confirm the withdraw of its native TADFU dart-rsm map (native_kis_launch_withdraw): the guest is not started. */
#define EL2_NATIVE_WITHDRAW 7

/* The mode of uefi_prepare and uefi_launch. */
#define UEFI_MODE_EL1 1 /* UEFI at EL1 under OpenBoot's EL2 (the handoff carries EXT_EL2) */
#define UEFI_MODE_EL2 2 /* the legacy EL2 jump */

/* The mode argument carries flags above its low byte (the monitor's `zc=0`; dbg_mbox.h's DBG_UEFI_FLAG_* are the same bits). */
#define UEFI_MODE_MASK    0xff
#define UEFI_FLAG_ZC_OFF  0x100 /* no zero-copy GOP, whatever the build: the shadow converter or the iBoot surface as without DCP_ZC.
                                 * Honoured only until the DCP swap has run once in this boot: a swap cannot be undone. */
#define UEFI_FLAG_SECBOOT 0x200 /* the one-shot Secure Boot boot for this prepare's handoff (the monitor's ob.secureboot=on|1),
                                 * OR-ed with the boot command line's ob.secureboot=1|on producer. An FD without the
                                 * capability ignores the record it produces. */

int uefi_launch(u64 fd_base, u64 fd_size, u64 entry, u64 fv_base, u64 fv_size, int mode);
int uefi_prepare(u64 fd_base, u64 fd_size, u64 entry, u64 fv_base, u64 fv_size, int mode);
/* The number of vCPUs the last uefi_prepare gave the guest (the handoff's CpuCount); 1 before it. */
u32 el2_guest_cpus(void);
/* Has uefi_prepare run in this boot (whatever it returned)? A prepare has side effects (the internal disk window's early bring-up, reserved ranges, USB ports named
 * in the handoff) that only a launch or a reboot ends, so a handover to a new OpenBoot image (`sideload image`) refuses after one. */
bool uefi_prepare_attempted(void);
/* Where the last uefi_prepare built the handoff: the address of a static array, never 0, so it says nothing about whether one was built. */
u64 uefi_last_handoff(void);
/* The entry for a launch of the FD window: requested when non-zero, otherwise the one the staged FD names at FD+4.
 * NULL with *entry set, or why there is none (the caller refuses the launch). */
const char *uefi_entry_for(u64 requested, u64 fd_base, u64 fd_size, u64 fv_base, u64 fv_size, u64 *entry);

/* Whether a launch at fd_base would get a window (uefi_window_policy over the carveout map): the RAM there is free, so writing the FD into it is safe. */
bool uefi_fd_base_is_free_ram(u64 fd_base);

/* The boot policy (boot_policy.h) over what the boot knows now: the main loop calls this every pass. At boot_launch_at_ms() after the first call (or as
 * soon as Space is seen) it picks menu or auto-boot, once; auto-boot is uefi_autoboot (or the macOS entry's one-shot for a macOS default). A MENU
 * says why on the Boot page. Nothing instructs a development image to boot, so it sits in its loop as before. */
void uefi_autoboot_poll(void);
bool uefi_autoboot_decided(void); /* the poll's one evaluation of the boot policy is done (the menu decision, or the autoboot that left the loop) */

/* The boot core's turn at the vANS controller's ANS coprocessor (an RTKit mailbox drain), for every wait the boot core makes between an early S1
 * bring-up and the jump: nothing else serves ANS until the guest's EL2 tick runs. Harmless when the controller is not up; empty without NVME_MED. */
void uefi_ans_service(void);

/* Prepare + launch of the FD at the default base with `target` (OPENBOOT_BOOT_TARGET_*) and the ESP partition GUID `esp` (GPT order, all zero: the
 * window's) in the handoff. chosen: the stored default picked them, so the firmware gets a boot-policy record whatever else is set. 0 never returns;
 * <0 = refused with a `boot: refused <code> <reason>` console line: -1 no entry in the FD, -2 prepare failed, -3 the NVMe window is not ok, -4 the
 * launch returned. */
int uefi_autoboot(u32 target, const u8 esp[16], bool chosen);

/* The monitor's `uefi prepare` / `uefi launch` with target=: the boot-policy record of that one command (boot_policy.h); NULL drops it. */
struct boot_launch_policy;
void uefi_set_monitor_policy(const struct boot_launch_policy *p);
/* dbgcore=give (all-cores test launches): the next uefi_launch parks the debug core and starts its cpu as a guest core before it builds the handoff; cleared when it ran. */
void uefi_set_give_dbg_core(bool on);
/* the guest's CPU count of the latest uefi_prepare */
u32 uefi_guest_cpus(void);

/* true: this boot reads OpenBoot's NVRAM settings (an OB_STANDALONE object, not held, no ob. token). */
bool uefi_boot_uses_settings(void);

/* The monitor's `boot auto` (the main core, from the debug loop): ends the debug hold of a DEBUG verdict and re-arms the one autoboot timer, so the
 * stored settings policy runs as in a boot with no host (the usual delay, Space still stops it). false: this boot was not held (nothing changed). */
bool uefi_boot_auto(void);

#endif
