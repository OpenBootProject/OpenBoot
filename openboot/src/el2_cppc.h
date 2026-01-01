/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The EL2 side of the guest's ACPI CPPC registers (CPUPERF_CPPC=1 images; native CPU frequency control). The window of cppc_model.h sits
 * above DRAM (IPA 0x1F001200000, 4 KiB), stage 2 leaves it unmapped, and every guest access translation-faults to EL2 where the pure
 * register model answers it (cppc_model.c, the counters of cppc_ctr.c). The trap only RECORDS requests; the one runtime PSC writer is the
 * CPPC applier of cpuperf_policy.c on the service core (cpuperf_runtime_step), which reads the requests through struct cpuperf_cppc_src.
 *
 * Register model: SystemMemory generic registers (32-bit DWORD accesses, 64-bit QWORD counters) behind _CPC of the SSDT built by
 * OpenBootAcpiDxe (OPENBOOT_ACPI_CPPC); no PCC, no FFH. Shim reason: Windows has no Apple DVFS driver; exit path: a native Windows driver.
 */
#ifndef EL2_CPPC_H
#define EL2_CPPC_H

#include "cpuperf_policy.h"
#include "el2_guest.h"
#include "el2_vgic.h"
#include "types.h"

/* Highest idx of each cluster advertised as Highest Performance (CeilingIndex of the handoff record): M 14 (4380 MHz), P 18 (4512 MHz).
 * The P cluster's idx 19 (4608 MHz) never took effect on hardware and is not advertised. */
#define EL2_CPPC_MAX_IDX_M 14u
#define EL2_CPPC_MAX_IDX_P 18u
/* The GUARANTEED level (cppc_cluster.guar_idx): a conservative sustained state, a design value (M 3696 MHz, P 3648 MHz). */
#define EL2_CPPC_GUARANTEED_IDX 8u

/* Main core, EL1 launch, before cpuperf_boot: builds the model from the T6050 tables and the ADT guest-CPU to cluster map, the counters
 * from the PSC words as read now, and prints one `cppc: window ...` line. A failure leaves the window dead (the accesses then read 0). */
void el2_cppc_prepare(u32 guest_cpus);

/* NULL until el2_cppc_prepare succeeded; the policy's CPPC source (cpuperf_policy.h). */
const struct cpuperf_cppc_src *el2_cppc_src(void);

/* Any vCPU. EL2_VGIC_NOT_MINE for anything outside the window (or not a decodable load/store); EL2_VGIC_EMULATED once the model answered and
 * ELR moved past the access (not moved for a counter read that found no stable snapshot: the access re-executes). */
enum el2_vgic_abort_result el2_cppc_handle_dabort(struct el2_frame *f);

/* The counters stand still in an EL2-held WFI (cppc_ctr.h): called by guest_wfi on entry and on exit, on the vCPU's own core. */
void el2_cppc_wfi_enter(u32 cpu);
void el2_cppc_wfi_exit(u32 cpu);

#endif
