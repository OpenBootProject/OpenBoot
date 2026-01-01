// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Fixed-width types for the core: the C library header on the host and on clang, the kernel headers under MSVC
 * (the WDK has no <stdint.h> in km\crt and the MSVC one conflicts with ntddk.h). Include before anything else. */
#ifndef OBHID_TYPES_H
#define OBHID_TYPES_H

#if defined(_MSC_VER) && !defined(__clang__)
#include <ntddk.h>
typedef INT8 int8_t;
typedef UINT8 uint8_t;
typedef INT16 int16_t;
typedef UINT16 uint16_t;
typedef INT32 int32_t;
typedef UINT32 uint32_t;
typedef INT64 int64_t;
typedef UINT64 uint64_t;
C_ASSERT(sizeof(int8_t) == 1 && sizeof(uint8_t) == 1);
C_ASSERT(sizeof(int16_t) == 2 && sizeof(uint16_t) == 2);
C_ASSERT(sizeof(int32_t) == 4 && sizeof(uint32_t) == 4);
C_ASSERT(sizeof(int64_t) == 8 && sizeof(uint64_t) == 8);
#define OBHID_LOAD_ACQ64(p) ((uint64_t)ReadAcquire64((const volatile LONG64 *)(p)))
#define OBHID_STORE_REL64(p, v) WriteRelease64((volatile LONG64 *)(p), (LONG64)(v))
#else
#include <stddef.h>
#include <stdint.h>
_Static_assert(sizeof(int8_t) == 1 && sizeof(uint8_t) == 1, "8");
_Static_assert(sizeof(int16_t) == 2 && sizeof(uint16_t) == 2, "16");
_Static_assert(sizeof(int32_t) == 4 && sizeof(uint32_t) == 4, "32");
_Static_assert(sizeof(int64_t) == 8 && sizeof(uint64_t) == 8, "64");
#define OBHID_LOAD_ACQ64(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define OBHID_STORE_REL64(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#endif

#endif
