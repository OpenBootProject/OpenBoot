/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obbt core: the only things the core takes from its environment. Plain C, no kernel headers, no globals, no print.
 * The WDK build defines OBBT_KERNEL (km\crt has no stdint.h or stdbool.h): the LLP64 builtin types give the same widths.
 * Elsewhere <stdint.h> types, identical to openboot/src/types.h, so the dbg_host runner is shared. */
#ifndef OBBT_OS_H
#define OBBT_OS_H

#if defined(OBBT_KERNEL)
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
#ifndef NULL
#define NULL ((void *)0)
#endif
#else
#include <stddef.h>
#include <stdint.h>
#ifndef DBG_HOST
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#else
#include "types.h"
#endif
#endif

/* memcpy and memset only (check_obbt_pure.sh pins that); the freestanding purity check has no C library headers */
#if defined(OBBT_KERNEL) || defined(DBG_HOST) || !defined(__STDC_HOSTED__) || __STDC_HOSTED__
#include <string.h>
#else
void *memcpy(void *, const void *, __SIZE_TYPE__);
void *memset(void *, int, __SIZE_TYPE__);
#endif

#if defined(_MSC_VER)
#define OBBT_INLINE static __inline
#else
#define OBBT_INLINE static inline
#endif

#endif
