/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See rdbench_core.h. */

#include "rdbench_core.h"

u64 rdbench_lba(u64 *state, u64 nsze, u32 pages)
{
    return bench_lba_next(state, nsze, pages);
}

struct sink {
    char *out;
    u32 cap, n;
    bool full;
};

static void put_char(struct sink *k, char c)
{
    if (k->n + 1 >= k->cap)
        k->full = true;
    else
        k->out[k->n++] = c;
}

static void put_str(struct sink *k, const char *s)
{
    while (*s)
        put_char(k, *s++);
}

static void put_u64(struct sink *k, u64 v)
{
    char d[20];
    u32 n = 0;

    do {
        d[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        put_char(k, d[--n]);
}

int rdbench_line(char *out, u32 cap, enum rdbench_kind kind, const struct rdbench_stats *s)
{
    struct sink k = {out, cap, 0, false};
    u64 us = s->elapsed_us ? s->elapsed_us : 1; /* a run too short to time is not a division by zero */

    switch (kind) {
    case RDBENCH_SEQ:
        put_str(&k, "rdbench: seq-rd 256MiB qd32 1MiB ");
        put_u64(&k, s->bytes / us); /* bytes per microsecond is MB/s */
        put_str(&k, " MB/s");
        break;
    case RDBENCH_RD4K_QD1:
        put_str(&k, "rdbench: rd4k qd1 avg ");
        put_u64(&k, s->ios ? s->sum_lat_us / s->ios : 0);
        put_str(&k, " us max ");
        put_u64(&k, s->max_lat_us);
        put_str(&k, " us");
        break;
    case RDBENCH_RD4K_QD32:
        put_str(&k, "rdbench: rd4k qd32 ");
        put_u64(&k, (u64)s->ios * 1000 / us); /* IOs per microsecond times 1000 is kIOPS */
        put_str(&k, " kIOPS");
        break;
    }
    if (k.full || cap == 0)
        return -1;
    out[k.n] = 0;
    return (int)k.n;
}

u32 rdbench_pct(const u32 *hist, u32 nbuckets, u64 total, u32 pct, u32 max_lat_us)
{
    u64 want = (total * pct + 99) / 100, seen = 0;

    for (u32 i = 0; i + 1 < nbuckets; i++) {
        seen += hist[i];
        if (want && seen >= want)
            return i;
    }
    return max_lat_us;
}

static void put_kv(struct sink *k, const char *key, u64 v)
{
    put_char(k, ' ');
    put_str(k, key);
    put_char(k, '=');
    put_u64(k, v);
}

/* v / 1000 with three decimals */
static void put_milli(struct sink *k, u64 v)
{
    u64 frac = v % 1000;

    put_u64(k, v / 1000);
    put_char(k, '.');
    put_char(k, (char)('0' + frac / 100));
    put_char(k, (char)('0' + frac / 10 % 10));
    put_char(k, (char)('0' + frac % 10));
}

int rdbench_ext_line(char *out, u32 cap, const struct rdbench_ext *e)
{
    struct sink k = {out, cap, 0, false};
    const struct rdbench_stats *s = &e->st;
    u64 us = s->elapsed_us ? s->elapsed_us : 1, ios = s->ios ? s->ios : 1, cpu = e->user_us + e->kernel_us;

    put_str(&k, "rdbench: phase=");
    put_str(&k, e->phase);
    put_kv(&k, "bytes", s->bytes);
    put_str(&k, " seconds=");
    put_u64(&k, us / 1000000);
    put_char(&k, '.');
    for (u64 d = 100000; d; d /= 10)
        put_char(&k, (char)('0' + us / d % 10));
    put_kv(&k, "mbps", s->bytes / us);
    put_kv(&k, "iops", (u64)s->ios * 1000000 / us);
    put_kv(&k, "ios", s->ios);
    put_kv(&k, "lat_avg_us", s->sum_lat_us / ios);
    put_kv(&k, "lat_p50_us", e->p50_us);
    put_kv(&k, "lat_p99_us", e->p99_us);
    put_kv(&k, "lat_max_us", s->max_lat_us);
    put_kv(&k, "threads", e->threads);
    put_kv(&k, "qd", e->qd);
    put_kv(&k, "block", e->block);
    put_kv(&k, "user_us", e->user_us);
    put_kv(&k, "kernel_us", e->kernel_us);
    put_str(&k, " cpu_us_per_io=");
    put_milli(&k, cpu * 1000 / ios);
    put_kv(&k, "stalls", e->stalls);
    put_kv(&k, "stall_us", e->stall_us);
    if (k.full || cap == 0)
        return -1;
    out[k.n] = 0;
    return (int)k.n;
}

u32 rdbench_crc32(u32 crc, const u8 *p, u32 n)
{
    crc = ~crc;
    for (u32 i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

u32 rdbench_first_diff(const u8 *a, const u8 *b, u32 n)
{
    u32 i = 0;

    while (i < n && a[i] == b[i])
        i++;
    return i;
}
