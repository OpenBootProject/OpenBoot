/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "altboot_gate.h"
#include "bootmac.h"
#include "ob_settings_write.h"

static struct ob_settings now_s;
static bool now_valid;

static void cat(char *d, size_t max, const char *s)
{
    size_t n = 0;

    while (n < max && d[n])
        n++;
    while (n + 1 < max && *s)
        d[n++] = *s++;
    if (n < max)
        d[n] = 0;
}

static int refuse(char *out, size_t max, const char *why)
{
    if (out && max) {
        out[0] = 0;
        cat(out, max, "obset: REFUSED: ");
        cat(out, max, why);
        cat(out, max, "\n");
    }
    return OBW_REFUSED;
}

int ob_settings_commit(const struct nvb_var *vars, u32 n, u64 token, bool own_token, char *out, size_t max)
{
    static char hint[16 + 64 + NVB_VALUE_MAX + 8];
    struct nvram_commit_req q = {.tag = "obset", .hint = hint, .vars = vars, .n = n, .token = token, .own_token = own_token};
    struct bootmac_restart r;
    int rc;

    if (!ab_vars_ours(vars, n))
        return refuse(out, max, "only OpenBoot's variables (GUID " OB_NV_GUID_TEXT ", names ob-*), 1 to 4 per call");
    if (!OB_SETTINGS_WRITE)
        return refuse(out, max, "this build does not write settings (OB_SETTINGS_WRITE=0)");

    hint[0] = 0;
    cat(hint, sizeof hint, "obset ");
    cat(hint, sizeof hint, vars[0].name);
    cat(hint, sizeof hint, " ");
    cat(hint, sizeof hint, vars[0].value ? vars[0].value : "-d");
    rc = nvram_commit(&q, out, max, &r);
    switch (rc) {
        case 0:
            if (r.img) { /* written and read back: the settings of this boot are the ones of that bank */
                ob_settings_parse(r.img, r.img_len, &now_s);
                now_valid = true;
            }
            return OBW_OK;
        case BOOTMAC_RM_NOOP:
            return OBW_NOOP;
        case BOOTMAC_RM_STOP:
            return OBW_STOP;
        case BOOTMAC_RM_FAILED:
            return OBW_FAILED;
        case BOOTMAC_RM_WEDGED:
            return OBW_WEDGED;
        case BOOTMAC_RM_LATCHED:
            return OBW_LATCHED;
    }
    return OBW_STOP;
}

const struct ob_settings *ob_settings_now(void)
{
    return now_valid ? &now_s : ob_settings_boot();
}
