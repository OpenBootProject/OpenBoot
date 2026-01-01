/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The reset-reason breadcrumbs of a boot (boot_crumbs.h). The lines are boot_crumbs_core.c's, the reads are here. */

#include "boot_crumbs.h"
#include "adt.h"
#include "boot_crumbs_core.h"
#include "pmu_errcount.h"
#include "spmi.h"
#include "string.h"
#include "utils.h"

static char g_line[3][320];
static struct crumb_pmu g_pmu; /* what read_pmu saw at boot, for boot_crumbs_pmu */

/* The primary PMU's scratchpad: two eight-byte reads (spmi_ext_read_long takes at most eight). Read only. */
static void read_pmu(struct crumb_pmu *p)
{
    struct pmu_ec_target t;
    char why[96];
    char path[64];
    spmi_dev_t *bus;

    memset(p, 0, sizeof *p);
    if (pmu_ec_select(adt, &t, why, sizeof why)) {
        snprintf(p->why, sizeof p->why, "%s", why);
        return;
    }
    p->sid = t.sid;
    p->scrpad = t.scrpad;
    snprintf(path, sizeof path, "/arm-io/%s", t.bus);
    bus = spmi_init(path);
    if (!bus) {
        snprintf(p->why, sizeof p->why, "the SPMI bus object of %s could not be opened", path);
        return;
    }
    for (u32 half = 0; half < CRUMB_SCRATCH_LEN / 8; half++) {
        int rc = -1;

        for (int tries = 0; tries < 2 && rc; tries++)
            rc = spmi_ext_read_long(bus, (u8)t.sid, (u16)(t.scrpad + half * 8), p->b + half * 8, 8);
        if (rc) {
            snprintf(p->why, sizeof p->why, "SPMI read of 0x%x failed (%d)", t.scrpad + half * 8, rc);
            spmi_shutdown(bus);
            return;
        }
    }
    spmi_shutdown(bus);
    p->ok = true;
}

void boot_crumbs_print(void)
{
    struct crumb_pmu p;
    int chosen = adt_path_offset(adt, "/chosen");
    u32 len;
    const char *s;

    read_pmu(&p);
    g_pmu = p;
    crumb_fmt_pmu(g_line[0], sizeof g_line[0], &p);
    s = chosen >= 0 ? adt_getprop(adt, chosen, "breadcrumbs-stage-one", &len) : NULL;
    crumb_fmt_iboot(g_line[1], sizeof g_line[1], "stage-one", s, s ? len : 0, false);
    s = chosen >= 0 ? adt_getprop(adt, chosen, "breadcrumbs-stage-two", &len) : NULL;
    crumb_fmt_iboot(g_line[2], sizeof g_line[2], "stage-two", s, s ? len : 0, true);
    for (int i = 0; i < 3; i++)
        printf("%s\n", g_line[i]);
}

bool boot_crumbs_pmu(u8 *boot_stage, u8 *error_count, u8 *error_stage)
{
    if (!g_pmu.ok)
        return false;
    *boot_stage = g_pmu.b[1];
    *error_count = g_pmu.b[2];
    *error_stage = g_pmu.b[3];
    return true;
}

int boot_crumbs_text(char *buf, size_t max)
{
    int n = 0;

    buf[0] = 0;
    for (int i = 0; i < 3 && g_line[i][0] && n >= 0 && (size_t)n < max; i++)
        n += snprintf(buf + n, max - n, "%s\n", g_line[i]);
    return n;
}
