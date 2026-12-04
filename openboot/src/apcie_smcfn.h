/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The AppleSMC 'pKW4' function-record rule (stream D, plan WU5-14). Pure: no MMIO, no globals.
 * PROVEN (SMC kext AppleSMCEmbeddedFunction::callFunction 0x11738): tag test 'pKW4' 0x117c8-0x117d4; count = (len - 12) / 4 must be
 * 1 (0x121a0-0x121b0, 0x11a78-0x11a80); value = argument word with its low halfword replaced by the low 16 bits of the call
 * parameter (0x11a84-0x11a94); key = record word 2 (0x11ea4); key size = GET_KEY_INFO dataSize (0x1223c-0x1225c), 4 for gP13 on this M5
 * (b-smckey-1 console.log:2564). Second source: M dcp.c:52. CEN powerOn passes parameter 1 for on, 0 for off (0xeb84-0xeba8). */
#ifndef APCIE_SMCFN_H
#define APCIE_SMCFN_H

#include "types.h"
#include "soc/t6050/apcie_t6050_params.h"

#define APCIE_TAG_PKW4 0x704b5734u /* 'pKW4' read as a little-endian u32 of the ADT bytes (record word 1) */

/* The gP13 key of the pci-bridge0 function-reset record (record word 2, bytes 'gP13'). Defined
 * here because the pKW4 classification rule scopes the raw-level answers (below) to this key. */
#define APCIE_SMC_KEY_GP13 0x67503133u

/* 0 and both outputs set; -1 tag is not 'pKW4'; -2 record absent/NULL, len not 12 + 4 (exactly one argument word) or NULL out.
 * The outputs are untouched on refusal. */
int apcie_pkw4_value(const struct apcie_fn_rec *rec, u32 param, u32 *key, u32 *value);

enum apcie_pwr_state { APCIE_PWR_OFF = 0, APCIE_PWR_ON = 1, APCIE_PWR_UNKNOWN = 2 };

/* Classify a READ_KEY value: key_size != 4 -> UNKNOWN; == value(param 1) -> ON; == value(param 0) -> OFF; else UNKNOWN.
 * A record the rule refuses is UNKNOWN. Hardware 2K: gP13 (and only gP13, key APCIE_SMC_KEY_GP13) can answer the
 * raw level 0/1 instead of the encoded word — raw 0 -> OFF, raw 1 -> ON; other pKW4 records (e.g. the warm-reset
 * 'bpli' record) gain no raw-level classification, and any other value is UNKNOWN. */
enum apcie_pwr_state apcie_pkw4_classify(const struct apcie_fn_rec *rec, u32 read_value, u32 key_size);

#endif
