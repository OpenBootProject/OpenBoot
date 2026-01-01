/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "altboot_gate.h"
#include "nor_flash.h"
#include "nvram_build.h"
#include "ob_settings.h"

int ab_pre_check(const struct ab_pre *p)
{
    if (p->jedec != NOR_JEDEC_M5)
        return AB_STOP_JEDEC;
    if (p->active < 0)
        return AB_STOP_CUR;
    if ((uint32_t)p->active != p->cur_bank &&
        !(p->written_gen && p->written_bank == p->active && (uint32_t)p->active < p->count &&
          p->banks[p->active].generation == p->written_gen))
        return AB_STOP_CUR;
    if (p->parse_err || p->crc_bad || !p->boot_volume)
        return AB_STOP_ACTIVE;
    if (p->count < 2 || (uint32_t)p->active >= p->count || p->target < 0 || (uint32_t)p->target >= p->count ||
        p->target == p->active || (uint32_t)p->target != ((uint32_t)p->active + 1) % p->count)
        return AB_STOP_TARGET;
    if (p->banks[p->target].valid && p->banks[p->target].generation >= p->banks[p->active].generation)
        return AB_STOP_TARGET;
    return AB_GO;
}

int ab_post_check(const struct ab_post *p)
{
    if (p->active < 0 || p->active != p->target || p->gen != p->new_gen || p->parse_err || p->crc_bad ||
        !p->alt_ok || !p->boot_ok || !p->others_same)
        return AB_STOP_VERIFY;
    return AB_GO;
}

static bool is_guid(const uint8_t *a, const uint8_t b[16])
{
    for (int i = 0; i < 16; i++) {
        if (a[i] != b[i])
            return false;
    }
    return true;
}

bool ab_vars_ours(const struct nvb_var *vars, uint32_t n)
{
    static const uint8_t ob[16] = OB_NV_GUID;

    if (!vars || !n || n > NVB_VARS_MAX)
        return false;
    for (uint32_t i = 0; i < n; i++) {
        const char *s = vars[i].name;

        if (!vars[i].guid || !s || !is_guid(vars[i].guid, ob) || s[0] != 'o' || s[1] != 'b' || s[2] != '-' || !s[3])
            return false;
    }
    return true;
}

bool ab_vars_ok(const struct nvb_var *vars, uint32_t n, bool ob_ok)
{
    static const char alt[] = "alt-boot-volume";

    if (n == 1 && vars && vars[0].guid && vars[0].name && vars[0].value && is_guid(vars[0].guid, NVB_SYS_GUID)) {
        const char *a = vars[0].name, *b = alt;

        while (*a && *a == *b)
            a++, b++;
        if (!*a && !*b)
            return true; /* altboot's one variable, whatever the settings gate says */
    }
    return ob_ok && ab_vars_ours(vars, n);
}

const char *ab_verdict_text(int verdict)
{
    switch (verdict) {
        case AB_GO:
            return "ok";
        case AB_STOP_JEDEC:
            return "the flash is not jedec c88317";
        case AB_STOP_CUR:
            return "the active bank does not agree with the ADT nvram-current-bank";
        case AB_STOP_ACTIVE:
            return "the active bank has a parse error, a bad CRC or no boot-volume";
        case AB_STOP_TARGET:
            return "the next bank in the ring is not an older bank than the active one";
        case AB_STOP_VERIFY:
            return "the flash does not show the new bank as the active one with the new value";
    }
    return "?";
}

const char *ab_build_text(int rc)
{
    switch (rc) {
        case NVB_E_HDR:
            return "the active bank is not a clean v3 bank";
        case NVB_E_CAP:
            return "the present records would exceed system_size or common_size";
        case NVB_E_TAIL:
            return "the bank has data after its last record";
        case NVB_E_NOTEMPLATE:
            return "no boot-volume record to take the System GUID from";
        case NVB_E_EXISTS:
            return "a present record of that name has another GUID than the variable's";
        case NVB_E_FULL:
            return "the compact bank does not fit the size field of the header";
        case NVB_E_ARG:
            return "the value is not acceptable";
        case NVB_E_GEN:
            return "the generation cannot grow";
        case NVB_E_CRC:
            return "a present record of the active bank has a bad CRC";
        case NVB_E_VERSION:
            return "the active bank header version is not 1";
        case NVB_E_GUID:
            return "the boot-volume GUID is not the K52 System GUID";
        case NVB_E_VERIFY:
            return "the built bank did not re-parse as the compact copy";
        case NVB_E_STATE:
            return "a record in a transition or unknown state may hold the live value (a lone 0x7e, or one of the written name)";
    }
    return "?";
}
