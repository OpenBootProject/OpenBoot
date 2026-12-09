/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * dcpx_sess.c: the table of the four dcpext sessions and the launch-latch query over all of them. Pure (no MMIO, no assembly): the host
 * test (tests/dbg_host/test_dcpx.c) builds it as is.
 */
#include "dcpx/dcpx_sess.h"
#include <stdarg.h>
#include "vsprintf.h"

static struct dcpx_sess sess[DCPX_NSESS];
static bool sess_ready;

static void __attribute__((format(printf, 3, 4))) path_of(char *b, size_t n, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(b, n, fmt, ap);
    va_end(ap);
}

static void sess_init(void)
{
    for (unsigned i = 0; i < DCPX_NSESS; i++) {
        struct dcpx_sess *s = &sess[i];

        s->idx = i;
        s->info.attach_rc = 1;
        path_of(s->p_asc, sizeof s->p_asc, "/arm-io/dcpext%u", i);
        path_of(s->p_dcp_dart, sizeof s->p_dcp_dart, "/arm-io/dart-dcpext%u", i);
        path_of(s->p_disp_dart, sizeof s->p_disp_dart, "/arm-io/dart-dispext%u", i);
        path_of(s->p_mapper, sizeof s->p_mapper, "mapper-dcpext%u", i);
    }
    sess_ready = true;
}

struct dcpx_sess *dcpx_sess(unsigned n)
{
    if (n >= DCPX_NSESS)
        return NULL;
    if (!sess_ready)
        sess_init();
    return &sess[n];
}

const struct dcpx_info *dcpx_info(const struct dcpx_sess *s)
{
    return &s->info;
}

bool dcpx_crashed(const struct dcpx_sess *s)
{
    return s->z.crashed;
}

/* the launch latch: any session that mapped a leaf keeps its DMA into this image's heap until reset */
bool dcpx_attached(void)
{
    for (unsigned i = 0; i < DCPX_NSESS; i++)
        if (dcpx_sess(i)->z.latched)
            return true;
    return false;
}
