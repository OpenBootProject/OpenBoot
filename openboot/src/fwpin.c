/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "string.h"
#include "fwpin.h"
#include "sha256.h"

static bool pinned(const struct obslot_view *s)
{
    return s && s->version >= 2 && s->n1_size != 0;
}

int fwpin_check(const struct obslot_view *s, const u8 *buf, u64 len, const char **why)
{
    u8 sha[SHA256_LEN];
    const char *dummy;

    if (!why)
        why = &dummy;
    *why = "";
    if (!s) {
        *why = "no-slot";
        return FWPIN_NO_SLOT;
    }
    if (!pinned(s)) {
        *why = "no-pin";
        return FWPIN_NO_PIN;
    }
    if (!buf || len != s->n1_size) {
        *why = "size";
        return FWPIN_SIZE;
    }
    sha256(buf, len, sha);
    if (memcmp(sha, s->n1_sha256, SHA256_LEN)) {
        *why = "sha256";
        return FWPIN_SHA256;
    }
    return FWPIN_OK;
}

int fwpin_esp(const struct obslot_view *s, const u8 *win_esp, const char **why)
{
    const char *dummy;

    if (!why)
        why = &dummy;
    *why = "";
    if (pinned(s) && win_esp && memcmp(win_esp, s->esp_guid, 16)) {
        *why = "esp";
        return FWPIN_ESP;
    }
    return FWPIN_OK;
}

bool fwpin_name(const struct obslot_view *s, char out[FWPIN_NAME_MAX])
{
    static const char hex[] = "0123456789abcdef";

    if (!pinned(s))
        return false;
    memcpy(out, "n1-", 3);
    for (u32 i = 0; i < 8; i++) {
        out[3 + 2 * i] = hex[s->n1_sha256[i] >> 4];
        out[4 + 2 * i] = hex[s->n1_sha256[i] & 15];
    }
    memcpy(out + 19, ".bin", 5);
    return true;
}
