/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Global MMIO read32 for the host-tested handoff producer (edk2_handoff.o). */

#include "types.h"

#ifndef OPENBOOT_UINT_TYPEDEFS
#define OPENBOOT_UINT_TYPEDEFS
typedef u32 UINT32;
typedef u64 UINT64;
typedef u16 UINT16;
typedef u8 UINT8;
#endif

UINT32 read32(UINT64 address)
{
    return *(volatile UINT32 *)(uintptr_t)address;
}
