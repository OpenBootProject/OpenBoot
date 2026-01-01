/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See dbg_pmp_m5a.h. Read-only by construction: the only accesses are the rd and coh callbacks. No DART init, no
 * PMP start, no write path of any kind. Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2
 * (ACPI CPPC with EL2-backed registers), later a native Windows driver. */
#include "dbg/dbg_pmp_m5a.h"
#include "dbg/dbg_util.h"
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
static size_t finish(struct out *o)
{
    if (o->cap < 2) {
        o->buf[0] = 0;
        return 0;
    }
    if (o->len == 0 || o->buf[o->len - 1] != '\n') {
        if (o->len == o->cap - 1)
            o->len--;
        o->buf[o->len++] = '\n';
    }
    o->buf[o->len] = 0;
    return o->len;
}

static u32 le32(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

/* the candidate span is accepted only inside the declared region with a sane bounded length (plan Global
 * Constraints); every check is on u64 so a wrapping off+size is refused, never read */
static bool span_ok(u32 off, u32 size)
{
    u64 end = (u64)off + size;

    return off % 4 == 0 && end <= DBG_PMP_M5A_SRAM_SIZE && size >= 8 && size <= DBG_PMP_M5A_SRAM_SIZE;
}

/* the four dart-pmp0 register witnesses, one guarded 32-bit read each, in the plan's order; a fault or SError
 * ends the walk with the phase line and returns false */
static bool dart_phase(dbg_hwprobe_rd rd, void *ctx, struct out *o)
{
    static const struct {
        const char *name;
        u64 pa;
    } rows[] = {
        {"tcr", DBG_PMP_M5A_DART_TCR_PA},
        {"ttbr", DBG_PMP_M5A_DART_TTBR_PA},
        {"protect", DBG_PMP_M5A_DART_PROTECT_PA},
        {"enable_streams", DBG_PMP_M5A_DART_ENABLE_STREAMS_PA},
    };

    for (u32 i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        u64 v = 0, esr = 0;
        int rc = rd(ctx, rows[i].pa, 4, &v, &esr);

        if (rc == 0) {
            add(o, "hwprobe pmp dart %s 0x%lx = 0x%08x\n", rows[i].name, (unsigned long)rows[i].pa, (u32)v);
            continue;
        }
        if (rc == 2)
            add(o, "hwprobe pmp dart 0x%lx serror\n", (unsigned long)rows[i].pa);
        else
            add(o, "hwprobe pmp dart 0x%lx fault esr=0x%lx\n", (unsigned long)rows[i].pa, (unsigned long)esr);
        return false;
    }
    return true;
}

/* refill the double buffer until span-relative byte `need` is buffered; a fault or SError is the tag phase line */
static int tag_ensure(dbg_pmp_m5a_coh coh, void *ctx, struct out *o, u64 base, u8 *buf, u32 span_size, u32 *buffered,
                      u32 need)
{
    while (*buffered < need) {
        u32 n = span_size - *buffered;
        int rc;

        if (n > DBG_PMP_M5A_TAG_CHUNK)
            n = DBG_PMP_M5A_TAG_CHUNK;
        rc = coh(ctx, base + *buffered, buf + *buffered % DBG_PMP_M5A_CRC_CHUNK, n);
        if (rc) {
            add(o, "hwprobe pmp tag 0x%lx %s\n", (unsigned long)(base + *buffered), rc == 2 ? "serror" : "fault");
            return -1;
        }
        *buffered += n;
    }
    return 0;
}

/* walk the tags of an accepted span; the blob is read in TAG-chunks through the double buffer and never beyond
 * the span; at most MAX_TAGS lines, at most TAG_PRINT payload bytes per line; false when a read faulted (the
 * caller stops: no later phase reads) */
static bool tag_phase(dbg_pmp_m5a_coh coh, void *ctx, struct out *o, u8 *buf, u32 span_off, u32 span_size)
{
    const u64 base = DBG_PMP_M5A_SRAM_PA + span_off;
    u32 pos = 0, buffered = 0, ntags = 0;

    while (pos + 8 <= span_size) {
        const u8 *p;
        u32 size, pay, i;
        bool printable = true;

        if (tag_ensure(coh, ctx, o, base, buf, span_size, &buffered, pos + 8))
            return false;
        p = buf + pos % DBG_PMP_M5A_CRC_CHUNK;
        for (i = 0; i < 4; i++)
            printable &= p[i] >= 0x20 && p[i] <= 0x7e;
        if (!printable) {
            add(o, "hwprobe pmp tags refuse off=0x%08x reason=key\n", pos);
            return true;
        }
        size = le32(p + 4);
        if ((u64)pos + 8 + size > span_size) {
            add(o, "hwprobe pmp tags refuse off=0x%08x reason=overflow\n", pos);
            return true;
        }
        pay = size < DBG_PMP_M5A_TAG_PRINT ? size : DBG_PMP_M5A_TAG_PRINT;
        if (pay && tag_ensure(coh, ctx, o, base, buf, span_size, &buffered, pos + 8 + pay))
            return false;
        add(o, "hwprobe pmp tag[%u] key=%c%c%c%c size=%u", ntags, p[0], p[1], p[2], p[3], size);
        if (pay) {
            const u8 *q = buf + (pos + 8) % DBG_PMP_M5A_CRC_CHUNK;

            add(o, " payload=0x");
            for (i = 0; i < pay; i++)
                add(o, "%02x", q[i]);
        }
        add(o, "\n");
        ntags++;
        if (ntags == DBG_PMP_M5A_MAX_TAGS) {
            add(o, "hwprobe pmp tags stop: max %u\n", (u32)DBG_PMP_M5A_MAX_TAGS);
            return true;
        }
        pos += 8 + size;
    }
    if (pos < span_size)
        add(o, "hwprobe pmp tags refuse off=0x%08x reason=trunc\n", pos);
    return true;
}

size_t dbg_pmp_m5a_format(dbg_hwprobe_rd rd, dbg_pmp_m5a_coh coh, void *ctx, char *buf, size_t cap)
{
    /* the tag walk double-buffers TAG_CHUNK through this buffer, so it is the larger of the two chunks */
    u8 chunk[DBG_PMP_M5A_CRC_CHUNK];
    struct out o = {buf, cap, 0};
    u32 crc = 0, span_off, span_size;

    if (cap == 0)
        return 0;
    add(&o, "hwprobe pmp: read-only resolver, no start, no writes\n");
    if (!rd || !coh) {
        add(&o, "hwprobe pmp: no reader\n");
        return finish(&o);
    }

    /* the fixed ASC word: M4's witness set plus CPU_STATUS */
    {
        u64 v = 0, esr = 0;
        int rc = rd(ctx, DBG_PMP_M5A_CPU_STATUS_PA, 4, &v, &esr);

        if (rc == 0)
            add(&o, "hwprobe pmp cpustatus 0x284e00048 = 0x%08x\n", (u32)v);
        else if (rc == 2) {
            add(&o, "hwprobe pmp cpustatus 0x284e00048 serror\n");
            return finish(&o);
        } else {
            add(&o, "hwprobe pmp cpustatus 0x284e00048 fault esr=0x%lx\n", (unsigned long)esr);
            return finish(&o);
        }
    }

    /* the first header bytes, for the offline container/layout identification */
    {
        int rc = coh(ctx, DBG_PMP_M5A_SRAM_PA, chunk, DBG_PMP_M5A_HEAD_BYTES);

        if (rc) {
            add(&o, "hwprobe pmp head 0x284500000 %s\n", rc == 2 ? "serror" : "fault");
            return finish(&o);
        }
        add(&o, "hwprobe pmp head 0x284500000 = ");
        for (u32 i = 0; i < DBG_PMP_M5A_HEAD_BYTES; i++)
            add(&o, "%02x", chunk[i]);
        add(&o, "\n");
    }

    /* the CRC32 of the whole region, chained over bounded chunks (provenance sanity, not a hash claim) */
    for (u32 off = 0; off < DBG_PMP_M5A_SRAM_SIZE; off += DBG_PMP_M5A_CRC_CHUNK) {
        u32 n = DBG_PMP_M5A_SRAM_SIZE - off;
        int rc;

        if (n > DBG_PMP_M5A_CRC_CHUNK)
            n = DBG_PMP_M5A_CRC_CHUNK;
        rc = coh(ctx, DBG_PMP_M5A_SRAM_PA + off, chunk, n);
        if (rc) {
            add(&o, "hwprobe pmp crc32 0x%lx %s\n", (unsigned long)(DBG_PMP_M5A_SRAM_PA + off), rc == 2 ? "serror" : "fault");
            return finish(&o);
        }
        crc = dbg_crc32(crc, chunk, n);
    }
    add(&o, "hwprobe pmp crc32 = 0x%08x\n", crc);

    /* the candidate span words, LE u32; an accepted span is walked, a refused one is not read at all */
    {
        int rc = coh(ctx, DBG_PMP_M5A_SPAN_OFF_PA, chunk, 8);

        if (rc) {
            add(&o, "hwprobe pmp span 0x%lx %s\n", (unsigned long)DBG_PMP_M5A_SPAN_OFF_PA, rc == 2 ? "serror" : "fault");
            return finish(&o);
        }
        span_off = le32(chunk);
        span_size = le32(chunk + 4);
    }
    if (!span_ok(span_off, span_size)) {
        add(&o, "hwprobe pmp span off=0x%08x size=0x%08x refuse\n", span_off, span_size);
        dart_phase(rd, ctx, &o);
        return finish(&o);
    }
    add(&o, "hwprobe pmp span off=0x%08x size=0x%08x ok\n", span_off, span_size);

    if (tag_phase(coh, ctx, &o, chunk, span_off, span_size))
        dart_phase(rd, ctx, &o);
    return finish(&o);
}
