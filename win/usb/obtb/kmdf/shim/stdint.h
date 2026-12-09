/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The kernel-mode CRT include directory of the WDK has no <stdint.h>; the user-mode one conflicts with ntddk.h. tbcore needs only
 * the fixed-width types, so this shim (ARM64, LLP64) is found first through /I win\usb\obtb\kmdf\shim. */
#ifndef OBTB_SHIM_STDINT_H
#define OBTB_SHIM_STDINT_H

typedef signed char int8_t;
typedef unsigned char uint8_t;
typedef short int16_t;
typedef unsigned short uint16_t;
typedef int int32_t;
typedef unsigned int uint32_t;
typedef long long int64_t;
typedef unsigned long long uint64_t;
typedef unsigned long long uintptr_t;
typedef long long intptr_t;

#define UINT8_MAX 0xffu
#define UINT16_MAX 0xffffu
#define UINT32_MAX 0xffffffffu
#define UINT64_MAX 0xffffffffffffffffull

#endif
