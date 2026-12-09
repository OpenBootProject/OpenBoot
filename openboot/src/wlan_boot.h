/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* WLAN_BOOT=1: EL2 boots the Apple N1 module ("Centauri", apcie0 port 0) during the UEFI launch and hands its Bluetooth function
 * 01:00.2 (106b:1903) to the guest as the only device of a PCI segment. The sequence is the one proven from the hold by the WLAN_UP probe
 * (the WLAN analysis notes Parts 2-9, runs wlan2-b2 .. i8); this file is its production form, without the probe's commands.
 *
 *   wlan_boot_reserve   uefi_prepare (EL1 launch), before the window check: one 2 MiB-aligned heap block for everything the module reaches
 *                       by DMA while it runs (the secondary "memswap" memory, the Bluetooth working copy, the image table, the control
 *                       function's MSI page) and the dart-apcie0 tables of stream 1 (control) and stream 3 (Bluetooth). Stage 2 takes the
 *                       whole block from the guest before it runs (wlan_boot_s2_unmap).
 *   wlan_boot_launch    uefi_launch, boot core, after cpuperf_boot (the SMC session is open and no vCPU runs): module power (gP13 through
 *                       the image's SMC engine), the macOS port order, the link, bus numbers, the root port's window and BAR0/BAR4 of the
 *                       boot ROM function. The module waits in its ROM stage; nothing else is sent.
 *   wlan_boot_fw        the guest's hypercall EL2_HVC_FID_WLAN_FW (x1 = guest address of the firmware blob, x2 = its length, x3 = the MADT's MSI frame), from
 *                       OpenBootAcpiDxe at ReadyToBoot (the blob is a file on the ESP): ROM image, preboot, re-enumeration, the secondary
 *                       memory, the second image, os stage, then the Bluetooth function: its BAR0, DART stream 3, RID2SID slot 3, the memswap
 *                       hand-over. ipc_status of the function stays 0: the guest's driver does its own main-stage start. The blob leaves
 *                       stream 1's map when the module is up (WLAN_S3_SUPER=1, a diagnostic build: it stays, and stream 3 maps the blob, the secondary
 *                       memory, the image table and the MSI page exactly as stream 1 does, wlan_plan.h; WLAN_S3_TRAP=1 on top of it: every page of the 40-bit
 *                       space stream 3 does not map goes to an EL2-held scratch page with a marker, which the diagnostics poll watches). One call per boot; the blob is first copied into the EL2-held block and checked against the slot's pin there (fwpin.h; the guest's pages are never read again), then sent from the copy; it runs on the calling vCPU (about 2 s) and prints nothing:
 *                       its lines go to the log the debug core's monitor reads (`wlanpt`).
 *   wlan_boot_handle_dabort  the guest's ECAM window (one bus, one device: wlan_vcfg.h).
 *
 * Device addresses: the module takes 40-bit addresses and all DRAM is at and above 2^40, so stream 3 maps the guest's RAM window at
 * IOVA = PA - WLAN_BOOT_DMA_OFFSET (the guest's driver subtracts it; the handoff record carries it), and the reserved range
 * [WLAN_BOOT_IOVA_RSVD, + WLAN_BOOT_IOVA_RSVD_SIZE) holds EL2's own pages (the working copy) and is never guest RAM.
 *
 * Shim reason: Windows has no model for an image-loaded, re-enumerating PCIe device whose control function must keep serving host memory;
 * exit path: a Windows driver on the control function takes the boot and memswap over, EL2 keeps only the port bring-up (the WLAN analysis notes 30). */
#ifndef WLAN_BOOT_H
#define WLAN_BOOT_H

#include "types.h"

#define WLAN_BOOT_ECAM_IPA  0x1F001400000ULL /* above DRAM: no stage-2 table, every access faults to EL2 */
#define WLAN_BOOT_ECAM_SIZE 0x100000u        /* bus 0 only */
#define WLAN_BOOT_BAR_IPA   0xb84000000ULL   /* the CPU address of PCI 0x84000000, where EL2 puts the function's BAR0 */
#define WLAN_BOOT_BAR_SIZE  0x10000u
/* WLAN_FN1: the Wi-Fi function's BAR0 follows the Bluetooth one, and the window the guest's host bridge decodes (the record's BarBase/BarSize) holds both */
#define WLAN_BOOT_BAR1_IPA  (WLAN_BOOT_BAR_IPA + WLAN_BOOT_BAR_SIZE)
#ifdef WLAN_FN1
#define WLAN_BOOT_WIN_SIZE  (2u * WLAN_BOOT_BAR_SIZE)
#else
#define WLAN_BOOT_WIN_SIZE  WLAN_BOOT_BAR_SIZE
#endif
/* WLAN_DMA_SHIFT=<bytes> (bt10): the guest's window moves up by that much in the module's address space, IOVA = PA - 2^40 + shift (a multiple of 32 MiB, below the
 * reserved range's start so the window still lies above it) */
#ifndef WLAN_BOOT_DMA_SHIFT
#define WLAN_BOOT_DMA_SHIFT 0
#endif
#define WLAN_BOOT_DMA_OFFSET (0x10000000000ULL - (u64)(WLAN_BOOT_DMA_SHIFT))
#define WLAN_BOOT_IOVA_RSVD  0x40000000ULL
#define WLAN_BOOT_IOVA_RSVD_SIZE 0x40000000ULL
/* The guest's GICv2m MSI frame (wlan_msi.h): the 4 KiB right above the ECAM window (OpenBootHandoff.h OPENBOOT_WLAN_HAS_MSI_FRAME derives it the
 * same way), SPIs 160..191 (free in the INTID map of usbpt_irq.h). */
#define WLAN_BOOT_MSI_FRAME_IPA (WLAN_BOOT_ECAM_IPA + WLAN_BOOT_ECAM_SIZE)
#define WLAN_BOOT_MSI_SPI_BASE  160u
#ifdef TB_SVC_PWR /* one frame for the Wi-Fi/BT function and the TB roots' devices: OPENBOOT_TB_MSI_SPI_COUNT (the firmware's OPENBOOT_ACPI_TB MADT) */
#define WLAN_BOOT_MSI_SPI_COUNT 96u
#else
#define WLAN_BOOT_MSI_SPI_COUNT 32u
#endif

/* status of wlan_boot_fw in x0 */
#define WLAN_BOOT_OK        0
#define WLAN_BOOT_E_OFF     -1 /* not prepared or the launch bring-up failed: nothing was sent */
#define WLAN_BOOT_E_ARGS    -2 /* the blob is not inside the guest's RAM, not aligned, or not an ftab with a manifest */
#define WLAN_BOOT_E_AGAIN   -3 /* already called in this boot */
#define WLAN_BOOT_E_ROM     -4 /* the ROM refused the image or did not reach preboot */
#define WLAN_BOOT_E_REENUM  -5 /* the link did not come back, or the function ids are not 1901/1902/1903 */
#define WLAN_BOOT_E_OS      -6 /* the second image did not reach the os stage */
#define WLAN_BOOT_E_BT      -7 /* the Bluetooth function is not in its os stage with ipc_status 0 */
#define WLAN_BOOT_E_PIN     -8 /* the firmware is not the one the measured slot pins (fwpin.h), or the EL2 copy could not be made: nothing was sent */
#define WLAN_BOOT_E_FRAME   -9 /* the MSI frame the firmware's MADT published is not the one EL2 serves: nothing was sent */

struct el2_s2;
struct el2_frame;
struct dbg_mbox;

/* what the poll reads, in the order of struct wlan_boot_log::pv */
enum wlan_boot_pv {
    WLAN_BOOT_PV_BT_STAGE,  /* Bluetooth BAR0 + 0x18 exec_stage */
    WLAN_BOOT_PV_BT_IPC,    /* Bluetooth BAR0 + 0x00 ipc_status, read only while exec_stage is 2 */
    WLAN_BOOT_PV_CTL_STAGE, /* control function BAR0 + 0x8000 exec_stage */
    WLAN_BOOT_PV_F80_0,     /* configuration word 0xf80 of 01:00.0, .1 and .2 (the firmware's reset/abort handshake) */
    WLAN_BOOT_PV_F80_1,
    WLAN_BOOT_PV_F80_2,
    WLAN_BOOT_PV_PORT100,   /* root port + 0x100 (an unmapped DMA latches bit 21: run wlan2-c5) */
    WLAN_BOOT_PV_DART100,   /* dart-apcie0 error words 0x100, 0x170, 0x174 */
    WLAN_BOOT_PV_DART170,
    WLAN_BOOT_PV_DART174,
    WLAN_BOOT_PV_BT_STS,    /* 01:00.2 config +0x04, command in the low half, status in the high half: status bit 12 (dword bit 28) is a Completer Abort the function received for a read it issued
                             * (an untranslated DMA: run wlan2-c5; bt5 +7716 ms) */
    WLAN_BOOT_PV_N
};

/* The text of the bring-up (a heap buffer): `wlanpt` on the debug core reads it through the mailbox. */
#define WLAN_BOOT_LOG_MAGIC 0x57424c47u /* 'WBLG' */
struct wlan_boot_log {
    u32 magic, len;
    u32 cap, state; /* state: enum below */
    u32 vcfg_reads, vcfg_writes, vcfg_absent, vcfg_bar_writes;
    u32 vcfg_cmd_writes, vcfg_msi_writes, cmd_now, bar_home;
    u32 vcfg_held, stage_now; /* guest command writes that cmd_hold kept from clearing memory/bus master; exec_stage at the latest ECAM access */
    /* the diagnostics poll (wlan_boot_poll): its own text, poll_cap bytes, follows this one's at text + cap; `wlanpt poll` reads it */
    u32 poll_len, poll_cap, polls, poll_skips;
    u32 poll_ms;       /* the latest poll, ms since the hand-over */
    u32 pv[WLAN_BOOT_PV_N]; /* its latest values, in the order of enum wlan_boot_pv */
    u32 pv_dead;       /* bit mask of the values whose read faulted: no longer read */
    u32 tbl_n, tbl_bad, tbl_first_ms, poll_drops; /* table pages checksummed, pages that differ now, +ms of the first change + 1 (0: none), log lines dropped */
    /* WLAN_S3_TRAP=1 (wlan_plan.h): the two scratch pages of stream 3's catch-all (class 0: IOVA below 1 GiB, class 1: the rest of the 40-bit space) against their marker */
    u32 trap_on, trap_first_ms; /* 1 when the catch-all is on; +ms of the first change of either page + 1 (0: none) */
    u32 trap_n[2], trap_off[2], trap_val[2]; /* per class: words that differ now, byte offset of the first one, its value */
    u32 msi_spi, msi_fwd, msi_foreign, msi_setspi; /* the SPI the guest's MSI is routed to (0 off), AIC events forwarded, other events, SETSPI writes */
    u32 msi_spurious, msi_other; /* port interrupts without the MSI cause; port interrupts that had another unmasked cause (masked then) */
    u32 msi_vfwd[2]; /* WLAN_MSI_REAL: of msi_fwd, the forwards that came by the function's own AIC vector (Bluetooth, Wi-Fi) */
    u32 msi_trial;   /* the bring-up check: state (enum of wlan_msi.h) | strikes << 8 | trials << 16 */
    char text[];
};
enum { WLAN_BOOT_ST_NONE, WLAN_BOOT_ST_RESERVED, WLAN_BOOT_ST_ROM, WLAN_BOOT_ST_FAILED, WLAN_BOOT_ST_UP };

int wlan_boot_reserve(u64 win_base, u64 win_size);
void wlan_boot_launch(volatile struct dbg_mbox *mb);
/* the held block for the stage-2 unmap; false when nothing is held */
bool wlan_boot_held_range(u64 *base, u64 *size);
/* el2_guest_launch_uefi, before the first guest entry: the held block leaves the guest's stage 2; false when that failed (the module is then
 * not booted: wlan_boot_fw answers WLAN_BOOT_E_OFF) */
bool wlan_boot_s2_unmap(struct el2_s2 *s);
/* frame = x3 of the hand-over: the MSI frame the firmware's MADT published (wlan_msi_frame_report); a tagged report that is not the frame EL2 serves is refused
 * (WLAN_BOOT_E_FRAME, nothing sent), an untagged one (older firmware) is taken unchecked with a console line */
s64 wlan_boot_fw(u64 pa, u64 len, u64 frame);
int wlan_boot_handle_dabort(struct el2_frame *f); /* enum el2_vgic_abort_result */
/* WLAN_BAR_SEQ=<mask> (bt10, a diagnostic build): the first two 4 KiB pages of the function's BAR0 leave stage 2 and EL2 forwards each guest access itself, so the
 * order in which the function sees the driver's main-stage start can be changed without a new driver (wlan_boot.c, bar_access). True for an IPA of those pages. */
bool wlan_boot_bar_ipa(u64 ipa);
/* The diagnostics poll, from el2_work_tick (every vCPU's tick; at most one runs at a time, and a busy lock skips the tick): read-only, every 10 ms for the
 * first minute after the hand-over and every 100 ms after, it logs each change of the values above with the time since the hand-over and checks
 * the DART tables of streams 1 and 3 against the snapshot taken at the hand-over. Nothing before the hand-over succeeded. */
void wlan_boot_poll(u64 now_us);
/* The Bluetooth function's MSI as an AIC event (the port captured the device's write to msi-address): an edge on the SPI the guest programmed,
 * the vector unmasked again. wlan_boot_irq_event takes an event word already read (exc_irq); wlan_boot_irq_take reads one (el2_guest_irq) while
 * a route is on. True: the event was the function's MSI. Quiet: no print, no lock but the vGIC lock. */
bool wlan_boot_irq_event(u32 event);
bool wlan_boot_irq_take(void);
bool wlan_boot_irq_armed(void); /* a Bluetooth MSI row is installed: an AIC event may be for it */
/* one line for `wlanpt`: the AIC state of the MSI vector, the port's MSI registers (read-only MMIO, any core) */
int wlan_boot_msi_diag(char *out, int cap);
/* the Bluetooth address of the machine (ADT /chosen mac-address-bluetooth0), false when absent */
bool wlan_boot_bdaddr(u8 out[6]);

#endif
