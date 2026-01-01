/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See pmp_m5b_main.h. Main-core unit: linked only into PMP_M5B=1 non-RELEASE images (the Makefile adds it to the
 * objects then); it may call the ASC/RTKit/DART/IOVA code because it never runs on the debug core. */
#ifndef DBG_HOST /* a host test builds from a tree with no firmware build: no generated header there */
#include "../build/build_cfg.h" /* RELEASE */
#endif
#include "dbg/dbg_config.h"     /* PMP_M5B */

#if defined(PMP_M5B) && !defined(RELEASE)

#include "pmp_m5b_main.h"
#include "dbg/dbg_util.h" /* dbg_vsnprintf: the firmware libc has no vsnprintf (dbg_main.c's reply uses it too) */
#include "asc.h"
#include "dart.h"
#include "iova.h"
#include "rtkit.h"
#include <stdarg.h>

struct out {
    char *buf;
    size_t cap, len;
};

static void __attribute__((format(printf, 2, 3))) add(struct out *o, const char *fmt, ...)
{
    va_list ap;
    size_t left = o->cap - o->len;
    int n;

    if (left <= 1)
        return;
    va_start(ap, fmt);
    n = dbg_vsnprintf(o->buf + o->len, (u32)left, fmt, ap);
    va_end(ap);
    o->len += (size_t)n < left ? (size_t)n : left - 1;
}

/* a cut text still ends in a newline */
static void finish(struct out *o)
{
    if (o->cap < 2) {
        o->buf[0] = 0;
        return;
    }
    if (o->len == 0 || o->buf[o->len - 1] != '\n') {
        if (o->len == o->cap - 1)
            o->len--;
        o->buf[o->len++] = '\n';
    }
    o->buf[o->len] = 0;
}

/* one `pmp-m5b: ptd t0|t1 ...` line: the 64-bit value and meta words of PMP-STATUS and DVFS-STATE from 32-bit
 * reads (value at +0, meta at +8); skipped when no reader was injected */
static void pmp_m5b_ptd(struct out *o, const char *tag, pmp_m5b_rd32 rd, void *ctx)
{
    if (!rd)
        return;
    add(o, "pmp-m5b: ptd %s pmp_status=0x%08x%08x meta=0x%08x%08x dvfs_state=0x%08x%08x meta=0x%08x%08x\n", tag,
        rd(ctx, PMP_M5B_PTD_PMP_STATUS_PA + 4), rd(ctx, PMP_M5B_PTD_PMP_STATUS_PA),
        rd(ctx, PMP_M5B_PTD_PMP_STATUS_PA + 12), rd(ctx, PMP_M5B_PTD_PMP_STATUS_PA + 8),
        rd(ctx, PMP_M5B_PTD_DVFS_STATE_PA + 4), rd(ctx, PMP_M5B_PTD_DVFS_STATE_PA),
        rd(ctx, PMP_M5B_PTD_DVFS_STATE_PA + 12), rd(ctx, PMP_M5B_PTD_DVFS_STATE_PA + 8));
}

bool pmp_m5b_boot(char *text, size_t cap, struct pmp_m5b_devs *devs, const char *name, size_t *used)
{
    struct out o = {text, cap, 0};
    u64 vm_base;

    if (used)
        *used = 0;
    if (!text || cap < 2 || !devs) {
        if (text && cap)
            text[0] = 0;
        return false;
    }
    text[0] = 0;

    /* the already-configured dart-pmp0, adopted with no register or TLB write */
    devs->dart = dart_adopt_adt("/arm-io/dart-pmp0", 0, 0);
    if (!devs->dart) {
        add(&o, "%s: dart adopt failed (partial, no RUN)\n", name);
        finish(&o);
        return false;
    }
    add(&o, "%s: dart adopted /arm-io/dart-pmp0 sid 0\n", name);
    vm_base = dart_vm_base(devs->dart);
    devs->iovad = iovad_init(vm_base + 0x10000000, vm_base + 0x20000000);
    if (!devs->iovad) {
        add(&o, "%s: iova domain failed (partial, no RUN)\n", name);
        finish(&o);
        return false;
    }
    devs->asc = asc_init("/arm-io/pmp0");
    if (!devs->asc) {
        add(&o, "%s: asc init failed (partial, no RUN)\n", name);
        finish(&o);
        return false;
    }
    devs->rtk = rtkit_init("pmp", devs->asc, devs->dart, devs->iovad, NULL, false);
    if (!devs->rtk) {
        add(&o, "%s: rtkit init failed (partial, no RUN)\n", name);
        finish(&o);
        return false;
    }

    /* the sole RUN writer; a timeout or crash leaves the factual partial result and nothing re-drives it */
    if (rtkit_boot_bounded(devs->rtk, PMP_M5B_BOOT_TIMEOUT_US))
        add(&o, "%s: rtkit boot ok (HELLO/EPMAP, sole RUN)\n", name);
    else
        add(&o, "%s: rtkit boot incomplete (partial: no retry, no stop, no chainload)\n", name);
    finish(&o);
    if (used)
        *used = o.len;
    return true;
}

int pmp_m5b_main_run(char *text, size_t cap, pmp_m5b_rd32 rd, pmp_m5b_wait wait, void *ctx)
{
    struct pmp_m5b_devs devs;
    size_t used;
    struct out o;

    if (!pmp_m5b_boot(text, cap, &devs, "pmp-m5b", &used))
        return 0; /* the partial line is written */
    o = (struct out){text, cap, used};

    if (rd)
        add(&o, "pmp-m5b: run cpu_control=0x%08x\n", rd(ctx, PMP_M5B_CPU_CONTROL_PA));
    /* read-only diagnosis of a start that did not finish: the ASC CPU status and whether dart-pmp0 logged a
     * translation fault of the PMP (t8110 ERROR +0x100, fault address +0x170/+0x174) */
    if (rd)
        add(&o, "pmp-m5b: diag cpu_status=0x%08x dart error=0x%08x addr=0x%08x%08x\n",
            rd(ctx, PMP_M5B_CPU_STATUS_PA), rd(ctx, PMP_M5B_DART_ERROR_PA), rd(ctx, PMP_M5B_DART_ERROR_PA + 0x74),
            rd(ctx, PMP_M5B_DART_ERROR_PA + 0x70));
    pmp_m5b_ptd(&o, "t0", rd, ctx);
    if (wait)
        wait(ctx, PMP_M5B_PTD_SAMPLE_MS);
    pmp_m5b_ptd(&o, "t1", rd, ctx);
    finish(&o);
    return 0;
}

#endif
