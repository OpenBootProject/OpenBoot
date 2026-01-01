/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#ifndef PMGR_H
#define PMGR_H

#include "types.h"

#define PMGR_DIE_OFFSET 0x2000000000

#define PMGR_DEVICE_ID GENMASK(15, 0)
#define PMGR_DIE_ID    GENMASK(31, 28)

#define PMGR_PS_ACTIVE  0xf
#define PMGR_PS_CLKGATE 0x4
#define PMGR_PS_PWRGATE 0x0

extern const char *pmgr_name;

int pmgr_init(void);

int pmgr_power_enable(u32 id);
int pmgr_power_disable(u32 id);

int pmgr_adt_path_offset_trace(const void *adt_ptr, int *path);

int pmgr_adt_power_enable(const char *path);
void pmgr_adt_power_report(const char *path, const char *tag);
int pmgr_adt_power_disable(const char *path);
int pmgr_adt_power_enable_index(const char *path, u32 index);
int pmgr_adt_power_disable_index(const char *path, u32 index);
int pmgr_adt_reset(const char *path);

int pmgr_reset(int die, const char *name);
/* The address of the power-state register of the device called name on that die, 0 when there is none (read-only use: forensics). Prints on a bad index. */
uintptr_t pmgr_ps_addr(int die, const char *name);
/* By id, not by name (APCIE_PHY_SW names two records, 156 with a PS word and 572 without). Read-only: no MMIO, no write. parents are
 * the four u16 slots at record +4, +6, +8, +0xa (the ApplePMGR v2 layout). 0 with *ps_addr = 0 when the record is no_ps; -1 when the
 * id is not found or an argument is NULL. */
int pmgr_ps_info_id(int die, u16 id, u64 *ps_addr, u8 *flags, u16 parents[4]);
int pmgr_power_on(int die, const char *name);

/* Read-only description of one PMGR device from the ADT table that pmgr_init() already parsed (Task E, forensics: no register is touched here, the caller reads ps_addr itself, guarded).
 * id = the device id (e.g. 362 GFX, 360 AFR, 359 GPX, 614 GFX_ASC, 615 GFX_BUSY, 616 GFX_SGX, 657 gfx1-asc). Returns 0 and fills *out, -1 when the id is not in the table, -2 when pmgr_init() did not succeed. */
struct pmgr_desc {
    u16 id;
    char name[17];
    u8 flags;            /* bit 4 (0x10) = virtual: no PS word of its own */
    u16 parent[2];       /* device ids, 0 = none */
    uintptr_t ps_addr;   /* PS word address on die 0, 0 for a virtual device or when the ps-regs index is bad */
    u8 raw[48];          /* the device record as it sits in the ADT, first raw_len bytes */
    u8 raw_len;
};
int pmgr_dev_describe(u16 id, struct pmgr_desc *out);

int pmgr_set_mode(uintptr_t addr, u8 target_mode);

u32 pmgr_get_feature(const char *name);

int pmgr_set_voltage_ctl(uint32_t offset);

#endif
