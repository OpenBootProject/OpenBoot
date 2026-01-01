/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pure half of pmu_errcount.h: which ADT node is the primary SPMI PMU, and the read, write and read-back of its error counter over a bus the caller supplies. */

#include "pmu_errcount.h"
#include <stdio.h>
#include <string.h>
#include "adt.h"

static bool name_starts(const char *name, const char *prefix)
{
    return name && !strncmp(name, prefix, strlen(prefix));
}

/* the first string of a compatible property is one of the SPMI PMU families (m1n1: compat[0] in "pmu,spmi", "pmu,d2422", "pmu,d2449") */
static bool spmi_pmu_compat(const void *adt, int node)
{
    static const char *const known[] = {"pmu,spmi", "pmu,d2422", "pmu,d2449"};
    u32 len = 0;
    const char *c = adt_getprop(adt, node, "compatible", &len);

    if (!c || !len)
        return false;
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
        if (strnlen(c, len) == strlen(known[i]) && !strncmp(c, known[i], len))
            return true;
    return false;
}

static bool u32_prop(const void *adt, int node, const char *name, u32 *v)
{
    u32 len = 0;
    const void *p = adt_getprop(adt, node, name, &len);

    if (!p || len < 4)
        return false;
    memcpy(v, p, sizeof *v);
    return true;
}

static void copy_name(char *dst, size_t n, const char *src)
{
    snprintf(dst, n, "%s", src ? src : "?");
}

int pmu_ec_select(const void *adt, struct pmu_ec_target *t, char *why, size_t whylen)
{
    int io = adt_path_offset(adt, "/arm-io");
    bool i2c_pmu = false;
    char i2c_bus[32] = "";

    if (io < 0) {
        snprintf(why, whylen, "no /arm-io node in the ADT");
        return -1;
    }
    int nbus = adt_get_child_count(adt, io);
    int bus = adt_first_child_offset(adt, io);

    for (; nbus > 0; nbus--, bus = adt_next_sibling_offset(adt, bus)) {
        const char *bname = adt_get_name(adt, bus);
        bool spmi = name_starts(bname, "nub-spmi") || name_starts(bname, "spmi");
        int n = adt_get_child_count(adt, bus);
        int pmu = adt_first_child_offset(adt, bus);

        if (!spmi && !name_starts(bname, "i2c"))
            continue;
        for (; n > 0; n--, pmu = adt_next_sibling_offset(adt, pmu)) {
            const char *pname = adt_get_name(adt, pmu);
            u32 primary, reg0, scrpad;

            if (!spmi) {
                if (pname && !strcmp(pname, "pmu") && !i2c_pmu) {
                    i2c_pmu = true;
                    copy_name(i2c_bus, sizeof i2c_bus, bname);
                }
                continue;
            }
            if (!spmi_pmu_compat(adt, pmu) || !u32_prop(adt, pmu, "is-primary", &primary) || primary != 1)
                continue;
            if (!u32_prop(adt, pmu, "reg", &reg0)) {
                snprintf(why, whylen, "primary PMU %s has no reg", pname);
                return -1;
            }
            if (reg0 > 0xf) { /* the SPMI slave id is 4 bits (spmi.c raw_command) */
                snprintf(why, whylen, "primary PMU %s: reg[0] 0x%x is not an SPMI slave id", pname, reg0);
                return -1;
            }
            if (!u32_prop(adt, pmu, "info-leg_scrpad", &scrpad)) {
                snprintf(why, whylen, "primary PMU %s has no info-leg_scrpad", pname);
                return -1;
            }
            if (scrpad > 0xffff - PMU_EC_REG_OFF) {
                snprintf(why, whylen, "primary PMU %s: info-leg_scrpad 0x%x leaves no 16-bit counter address", pname, scrpad);
                return -1;
            }
            copy_name(t->bus, sizeof t->bus, bname);
            copy_name(t->node, sizeof t->node, pname);
            t->sid = reg0;
            t->scrpad = scrpad;
            t->addr = scrpad + PMU_EC_REG_OFF;
            return 0;
        }
    }
    if (i2c_pmu)
        snprintf(why, whylen, "the PMU is on i2c (%s/pmu), not SPMI: not handled", i2c_bus);
    else
        snprintf(why, whylen, "no primary SPMI PMU (is-primary 1, compatible pmu,spmi) under /arm-io nub-spmi*|spmi*");
    return -1;
}

bool pmu_ec_kernel_vbar(u64 vbar)
{
    return vbar >> 48 == 0xffff;
}

static int read_tries(const struct pmu_ec_ops *ops, u32 addr)
{
    for (int i = 0; i < PMU_EC_TRIES; i++) {
        u8 v;

        if (!ops->read8(ops->ctx, addr, &v))
            return v;
        ops->pause(ops->ctx);
    }
    return -1;
}

void pmu_ec_reset(const struct pmu_ec_ops *ops, u32 addr, struct pmu_ec_result *r)
{
    bool wrote = false;

    r->outcome = PMU_EC_WRITE_FAILED;
    r->after = -1;
    r->before = read_tries(ops, addr);
    for (int i = 0; i < PMU_EC_TRIES && !wrote; i++) {
        if (!ops->write8(ops->ctx, addr, 0))
            wrote = true;
        else
            ops->pause(ops->ctx);
    }
    if (!wrote)
        return;
    r->after = read_tries(ops, addr);
    r->outcome = r->after < 0 ? PMU_EC_UNVERIFIED : r->after ? PMU_EC_NOT_ZERO : PMU_EC_RESET;
}
