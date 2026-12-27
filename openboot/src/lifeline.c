/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "lifeline.h"
#include "lifeline_ring.h"
#include "dbg/dbg_config.h"
#include "iodev.h"
#include "smp.h"
#include "string.h"
#include "utils.h"
#include "xnuboot.h"

/*
 * DRAM log carveout.  Deliberately dumb: byte append into a ring, no
 * allocation, safe to call from exception context (only relies on the
 * identity-mapped carveout page).  Writers can race; the ring tolerates a
 * torn line much better than a lost boot log.
 */

static lifeline_log_t *log_hdr(void)
{
    return (lifeline_log_t *)(uintptr_t)LIFELINE_LOG_BASE;
}

void lifeline_log_init(void)
{
    lifeline_ring_init(log_hdr());
}

void lifeline_time_calibrate(u64 host_epoch_seconds)
{
    lifeline_log_t *h = log_hdr();
    u64 freq;
    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    if (!freq || !host_epoch_seconds || h->magic != LIFELINE_LOG_MAGIC)
        return;
    u64 ticks;
    asm volatile("mrs %0, CNTPCT_EL0" : "=r"(ticks));
    h->ticks_base = ticks;
    h->time_base = host_epoch_seconds - ticks / freq;
    sysop("dmb sy");
    printf("lifeline: wall clock calibrated: %lu\n", host_epoch_seconds);
}

/* Howard Hinnant's civil_from_days: days since 1970-01-01 -> y/m/d. */
static void epoch_to_ymd(u64 epoch, u32 *y, u32 *mo, u32 *d)
{
    u64 z = epoch / 86400 + 719468;
    u64 era = z / 146097;
    u64 doe = z - era * 146097;
    u64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    u64 yy = yoe + era * 400;
    u64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    u64 mp = (5 * doy + 2) / 153;
    *d = (u32)(doy - (153 * mp + 2) / 5 + 1);
    *mo = (u32)(mp < 10 ? mp + 3 : mp - 9);
    *y = (u32)(yy + (*mo <= 2));
}

/* Called from iodev_console_write(): append to the ring, stamped with the
 * wall clock once calibrated (host-provided epoch), else uptime. */
void lifeline_log_write(const void *buf, size_t len)
{
    lifeline_log_t *h;
    const char *p = buf;

    /* before the layout is resolved the ring has no address: the console's bytes wait in a bounded buffer (ob_layout.c) and are written here once it has */
    if (ob_layout.state != OB_LAYOUT_READY) {
        ob_layout_early_write(buf, len);
        return;
    }
    h = log_hdr();
    if (h->magic != LIFELINE_LOG_MAGIC || !len)
        return;

    u64 freq;
    asm volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    char stamp[32];
    size_t stamp_len = 0;
    /* stamp only real fragments: single bytes (e.g. lone newlines) would
     * bloat the ring with 22-byte stamps each */
    if (freq && len >= 3) {
        u64 ticks;
        asm volatile("mrs %0, CNTPCT_EL0" : "=r"(ticks));
        if (h->time_base) {
            u64 epoch = h->time_base + (ticks - h->ticks_base) / freq;
            u32 y, mo, d;
            epoch_to_ymd(epoch, &y, &mo, &d);
            stamp_len = snprintf(stamp, sizeof(stamp), "[%04u-%02u-%02u %02u:%02u:%02u] ",
                                 y, mo, d, (unsigned)(epoch / 3600 % 24),
                                 (unsigned)(epoch / 60 % 60), (unsigned)(epoch % 60));
        } else {
            u64 sec = ticks / freq;
            u64 msec = (ticks % freq) * 1000 / freq;
            stamp_len = snprintf(stamp, sizeof(stamp), "[uptime %lu.%03lu] ", sec, msec);
        }
    }

    u64 off = h->write_off;
    for (size_t i = 0; i < stamp_len + len; i++) {
        char c = i < stamp_len ? stamp[i] : p[i - stamp_len];
        h->data[off % LIFELINE_LOG_DATA] = c;
        off++;
    }

    sysop("dmb sy");
    h->write_off = off;
    sysop("dmb sy");
}

void lifeline_log_dump_previous(void)
{
    lifeline_ring_dump_previous(log_hdr(), iodev_console_write);
}

void lifeline_log_boot(void)
{
    lifeline_ring_boot(log_hdr(), iodev_console_write);
}

/* ---------- host-facing log API (proxy ops) ---------- */

u64 lifeline_log_write_off(void)
{
    lifeline_log_t *h = log_hdr();
    return h->magic == LIFELINE_LOG_MAGIC ? h->write_off : 0;
}

u64 lifeline_log_generation(void)
{
    lifeline_log_t *h = log_hdr();
    return h->magic == LIFELINE_LOG_MAGIC ? h->generation : 0;
}

/* Copy the logical stream [offset, offset+len) (absolute positions, like a
 * file) into a contiguous bounce buffer the host can MEMREAD.  Returns the
 * byte count; the bounce address comes from lifeline_log_bounce(). */
#define ll_log_bounce ((u8 *)(uintptr_t)LIFELINE_LOG_BOUNCE_BASE)

u64 lifeline_log_linearize(u64 offset, u64 len)
{
    lifeline_log_t *h = log_hdr();
    if (h->magic != LIFELINE_LOG_MAGIC)
        return 0;
    if (offset >= h->write_off)
        return 0;
    if (len > LIFELINE_LOG_SIZE)
        len = LIFELINE_LOG_SIZE;
    if (offset + len > h->write_off)
        len = h->write_off - offset;
    for (u64 i = 0; i < len; i++)
        ll_log_bounce[i] = h->data[(offset + i) % LIFELINE_LOG_DATA];
    return len;
}

u64 lifeline_log_tail(char *buf, u64 max)
{
    lifeline_log_t *h;
    u64 len;

    if (ob_layout.state != OB_LAYOUT_READY)
        return 0;
    h = log_hdr();
    if (h->magic != LIFELINE_LOG_MAGIC)
        return 0;
    len = h->write_off < max ? h->write_off : max;
    len = len > LIFELINE_LOG_DATA ? LIFELINE_LOG_DATA : len;
    for (u64 i = 0; i < len; i++)
        buf[i] = h->data[(h->write_off - len + i) % LIFELINE_LOG_DATA];
    return len;
}

void *lifeline_log_bounce(void)
{
    return ll_log_bounce;
}

/* Reset the ring (old records are discarded; new writes reuse the space,
 * dashcam-style).  The on-disk copy is left alone: sync after clear to
 * truncate it too. */
void lifeline_log_clear(void)
{
    lifeline_log_t *h = log_hdr();
    if (h->magic != LIFELINE_LOG_MAGIC)
        return;
    h->magic = 0;
    sysop("dmb sy");
    h->write_off = 0;
    h->generation++;
    h->magic = LIFELINE_LOG_MAGIC;
    sysop("dsb sy");
    printf("lifeline: log cleared (gen %lu)\n", h->generation);
}

/* Append host-supplied text (the USB write path): addr/len point at target
 * memory the host MEMWRITEed first. */
u64 lifeline_log_write_mem(u64 addr, u64 len)
{
    if (!addr || len > 0x10000)
        return 0;
    lifeline_log_write((const void *)addr, len);
    return len;
}
