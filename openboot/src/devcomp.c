/* SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "devcomp.h"

/* One array of accepted versions per family: the strings the binding source tests (check_devcomp.sh compares them). */
static const char *const v_aic[] = {"aic,1", "aic,2", "aic,3"};
static const char *const v_dart[] = {"dart,t8020", "dart,t6000", "dart,t8110"};
static const char *const v_mcc[] = {"mcc,t8103", "mcc,t8112", "mcc,t6000", "mcc,t6020", "mcc,t8122",
                                    "mcc,t8132", "mcc,t8140", "mcc,t6030", "mcc,t6031", "mcc,t6041"};
static const char *const v_atc_phy[] = {"atc-phy,t8103", "atc-phy,t8112", "atc-phy,t6000", "atc-phy,t6020",
                                        "atc-phy,t8122", "atc-phy,t8130", "atc-phy,t8132"};
static const char *const v_apcie[] = {"apcie,t8103", "apcie,t6000", "apcie,t8112", "apcie,t8122", "apcie,t6030",
                                      "apcie,t6020", "apcie,t6031", "apcie,t8132", "apcie,t6040"};
static const char *const v_apcie_ge[] = {"apcie-ge,t6020"};
static const char *const v_sart[] = {"sart,t8015"};
static const char *const v_nvram[] = {"nvram,nor"};
static const char *const v_i2c[] = {"i2c,s5l8940x"};
static const char *const v_spmi[] = {"spmi,gen3"};
static const char *const v_aapl_spmi[] = {"aapl,spmi"};
static const char *const v_usbc[] = {"usbc,manager", "usbc,cd3217", "usbc,sn201202x,spmi"};
static const char *const v_dptx_phy[] = {"dptx-phy,t8112", "dptx-phy,t602x"};

#define ROW(nm, path, fam, vers, src, need, reg)                                                                       \
    {nm, path, fam, vers, (u32)(sizeof(vers) / sizeof((vers)[0])), src, need, reg}

/* check_devcomp.sh reads these lines: keep one ROW per line. */
const struct devcomp devcomp_table[] = {
    ROW("aic", "/arm-io/aic", "aic,", v_aic, "aic.c", true, true),
    ROW("dart", "/arm-io", "dart,", v_dart, "dart.c", true, true),
    ROW("mcc", "/arm-io/mcc", "mcc,", v_mcc, "mcc.c", true, true),
    ROW("atc-phy", "/arm-io", "atc-phy,", v_atc_phy, "kboot_atc.c", false, true),
    ROW("apcie", "/arm-io", "apcie,", v_apcie, "pcie.c", false, true),
    ROW("apcie-ge", "/arm-io", "apcie-ge,", v_apcie_ge, "pcie.c", false, true),
    ROW("sart", "/arm-io", "sart,", v_sart, "sart.c", false, true),
    ROW("nvram", "/arm-io/qspi", "nvram,", v_nvram, "bootmac.c", false, true),
    ROW("i2c", "/arm-io", "i2c,", v_i2c, "tps6598x.c", false, true),
    ROW("spmi", "/arm-io", "spmi,", v_spmi, "tps6598x.c", false, true),
    ROW("aapl-spmi", "/arm-io", "aapl,spmi", v_aapl_spmi, "tps6598x.c", false, true),
    ROW("usbc", "/arm-io", "usbc,", v_usbc, "tps6598x.c", false, true),
    ROW("dptx-phy", "/arm-io", "dptx-phy,", v_dptx_phy, "dcp/dptx_phy.c", false, true),
};
const unsigned devcomp_n = sizeof(devcomp_table) / sizeof(devcomp_table[0]);

/* The length of the NUL-terminated entry at p inside [p, end), or -1 when there is no NUL before end. */
static int entry_len(const char *p, const char *end)
{
    int n = 0;

    while (p + n < end) {
        if (!p[n])
            return n;
        n++;
    }
    return -1;
}

static bool same(const char *a, int alen, const char *b)
{
    int i = 0;

    for (; i < alen; i++)
        if (b[i] != a[i] || !b[i])
            return false;
    return b[i] == 0;
}

static bool starts(const char *a, int alen, const char *prefix)
{
    for (int i = 0; prefix[i]; i++)
        if (i >= alen || a[i] != prefix[i])
            return false;
    return true;
}

int devcomp_match(const char *compat_list, u32 len, const struct devcomp **c, u32 *colour)
{
    *c = NULL;
    *colour = DC_RED;
    if (!compat_list)
        return 0;
    for (unsigned r = 0; r < devcomp_n; r++) {
        const struct devcomp *row = &devcomp_table[r];
        bool fam = false;
        const char *p = compat_list, *end = compat_list + len;

        while (p < end) {
            int n = entry_len(p, end);

            if (n < 0)
                break;
            if (n > 0) {
                for (u32 v = 0; v < row->n_versions; v++)
                    if (same(p, n, row->versions[v])) {
                        *c = row;
                        *colour = DC_GREEN;
                        return 0;
                    }
                if (starts(p, n, row->family))
                    fam = true;
            }
            p += n + 1;
        }
        if (fam) {
            *c = row;
            *colour = DC_YELLOW;
            return 0;
        }
    }
    return 0;
}
