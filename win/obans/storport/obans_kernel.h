/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Force-included (/FI) into every obans translation unit of the kernel build: the WDK km\crt has no stdint.h or stdbool.h, so the core's
 * types (LLP64 builtins of the same widths, also for vans_regs.h) and the barriers it asks for come from here. */
#ifndef OBANS_KERNEL_H
#define OBANS_KERNEL_H

#include <intrin.h>
#include <stddef.h>

#define OBANS_OWN_TYPES
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
#ifndef __cplusplus
typedef unsigned char bool;
#define true 1
#define false 0
#endif
#define VANS_U8 u8
#define VANS_U32 u32
#define VANS_U64 u64
#define ANSN_U8 u8
#define ANSN_U32 u32
#define ANSN_U64 u64

#define OBANS_RMB() __dmb(_ARM64_BARRIER_SY)
#define OBANS_WMB() __dmb(_ARM64_BARRIER_SY)
/* StartIo prepares commands outside the interrupt lock, on several processors at once (inline LSE instructions at /arch:armv8.1) */
#define OBANS_CAS32(p, was, now) (_InterlockedCompareExchange((volatile long *)(p), (long)(now), (long)(was)) == (long)(was))
#define OBANS_AND32(p, m) ((void)_InterlockedAnd((volatile long *)(p), (long)(m)))
#define OBANS_CAS64(p, was, now) (_InterlockedCompareExchange64((volatile __int64 *)(p), (__int64)(now), (__int64)(was)) == (__int64)(was))
#define OBANS_AND64(p, m) ((void)_InterlockedAnd64((volatile __int64 *)(p), (__int64)(m)))
#define OBANS_INC32(p) ((void)_InterlockedIncrement((volatile long *)(p)))

#endif
