/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obtb_el2_km: the kernel glue of core/obtb_el2 for obtb and obatc: the hypercall (obhid's armasm64 stub ObhidHvcRegs, built into
 * both drivers by tools/win/vm/tb-build.cmd), KeQueryInterruptTime and the wait (stall <= 50 us, else a sleep), the performance
 * counter and the interrupt mask (DAIF I and F) around each timed hypercall, and the NTSTATUS of an outcome. PASSIVE_LEVEL only
 * (the sleep). */
#ifndef OBTB_EL2_KM_H
#define OBTB_EL2_KM_H

#include <ntddk.h>
#include "obtb_el2.h"

void ObtbEl2Init(struct obtb_el2 *e, unsigned port);
NTSTATUS ObtbEl2Status(enum obtb_el2_out o);

#endif
