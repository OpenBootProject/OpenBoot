// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Build shim for the EWDK cl build only (build.cmd puts msvc\ first on /I and passes /X): the WDK km\crt has no stdint.h, and the MSVC
 * one drags in vcruntime.h, which clashes with km\crt\crtdefs.h. Fixed-width types of the LLP64 ARM64 target; the core uses these names
 * and UINT32_MAX / uintptr_t only (checked by grep when a core file is added). Not used by the Linux host build or clang. */
#ifndef AGX_MSVC_STDINT_H
#define AGX_MSVC_STDINT_H

typedef signed char        int8_t;
typedef short              int16_t;
typedef int                int32_t;
typedef long long          int64_t;
typedef unsigned char      uint8_t;
typedef unsigned short     uint16_t;
typedef unsigned int       uint32_t;
typedef unsigned long long uint64_t;
typedef long long          intptr_t;
typedef unsigned long long uintptr_t;

#define INT8_MAX    127
#define INT16_MAX   32767
#define INT32_MAX   2147483647
#define INT64_MAX   9223372036854775807LL
#define UINT8_MAX   0xffu
#define UINT16_MAX  0xffffu
#define UINT32_MAX  0xffffffffu
#define UINT64_MAX  0xffffffffffffffffULL

#endif
