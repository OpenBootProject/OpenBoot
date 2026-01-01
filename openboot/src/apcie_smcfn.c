/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The AppleSMC 'pKW4' function-record rule (plan WU5-14); labels in apcie_smcfn.h. Pure. */
#include "apcie_smcfn.h"

int apcie_pkw4_value(const struct apcie_fn_rec *rec, u32 param, u32 *key, u32 *value)
{
    if (!rec || !rec->present || !key || !value)
        return -2;
    /* PROVEN SMC 0x117c8-0x117d4: tag test */
    if (rec->w[1] != APCIE_TAG_PKW4)
        return -1;
    /* PROVEN SMC 0x121a0-0x121b0, 0x11a78-0x11a80: count = (len - 12) / 4 must be 1; a length that is not 12 + 4 is refused */
    if (rec->len != 16)
        return -2;
    *key = rec->w[2];                                /* PROVEN SMC 0x11ea4 */
    *value = (rec->w[3] & 0xffff0000u) | (param & 0xffffu); /* PROVEN SMC 0x11a84-0x11a94 */
    return 0;
}

enum apcie_pwr_state apcie_pkw4_classify(const struct apcie_fn_rec *rec, u32 read_value, u32 key_size)
{
    u32 k, on, off;
    if (key_size != 4) /* PROVEN SMC 0x1223c-0x1225c: dataSize 4 for gP13 */
        return APCIE_PWR_UNKNOWN;
    if (apcie_pkw4_value(rec, 1, &k, &on) || apcie_pkw4_value(rec, 0, &k, &off))
        return APCIE_PWR_UNKNOWN;
    if (read_value == on)
        return APCIE_PWR_ON;
    if (read_value == off)
        return APCIE_PWR_OFF;
    /* hardware 2K: gP13 answered READ_KEY with the raw level 0 (console d-bu-2k:630-631); the raw
     * level is scoped to the gP13 key only — no other pKW4 record gains this rule */
    if (k == APCIE_SMC_KEY_GP13 && read_value <= 1)
        return read_value ? APCIE_PWR_ON : APCIE_PWR_OFF;
    return APCIE_PWR_UNKNOWN;
}
