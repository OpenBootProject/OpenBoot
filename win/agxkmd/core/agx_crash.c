/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The crash log parser (S12): see agx_crash.h. The bodies are the monitor's cl_u32 / cl_text / the decode half of crashlog_of, moved; the only change is that every
 * read is bounded by n. No OS include. */
#include "agx_crash.h"

uint32_t agx_crash_word(const uint8_t *p, size_t n, size_t off)
{
    if (p == NULL || n < 4 || off > n - 4)
        return 0;
    return (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) | ((uint32_t)p[off + 2] << 16) | ((uint32_t)p[off + 3] << 24);
}

static uint64_t crash_q(const uint8_t *p, size_t n, size_t off)
{
    return (uint64_t)agx_crash_word(p, n, off) | (uint64_t)agx_crash_word(p, n, off + 4) << 32;
}

int agx_crash_parse(const uint8_t *p, size_t n, struct agx_crash *o)
{
    *o = (struct agx_crash){0};
    if (p == NULL || n < 4)
        return 0;
    o->first[0] = agx_crash_word(p, n, 0);
    o->first[1] = agx_crash_word(p, n, 4);
    if (o->first[0] != AGX_CRASH_CLHE)
        return 0;
    o->kind = AGX_CRASH_HDR;
    o->version = agx_crash_word(p, n, 4);
    o->size = agx_crash_word(p, n, 8);
    o->flags = agx_crash_word(p, n, 12);
    o->limit = o->size > n ? (uint32_t)n : o->size;
    o->dump_end = o->limit < AGX_CRASH_DUMP_MAX ? o->limit : AGX_CRASH_DUMP_MAX;
    /* the verdict: a 'Crg8' register section with a pc means the firmware took an exception */
    for (uint32_t q = 0x20; q + 0x358 <= o->limit; q += 4)
        if (agx_crash_word(p, n, q) == AGX_CRASH_CRG8 && (agx_crash_word(p, n, q + 0x118) | agx_crash_word(p, n, q + 0x11c))) {
            o->crashed = 1;
            o->crg8_off = q;
            o->pc = crash_q(p, n, q + 0x118);
            o->lr = crash_q(p, n, q + 0x108);
            o->far_addr = crash_q(p, n, q + 0x340);
            o->esr = agx_crash_word(p, n, q + 0x350);
            o->x0 = crash_q(p, n, q + 0x18);
            o->x4 = crash_q(p, n, q + 0x38);
            break;
        }
    return 1;
}

size_t agx_crash_text_runs(const uint8_t *p, size_t n, void (*cb)(void *ctx, const char *run), void *ctx)
{
    char line[AGX_CRASH_TEXT_LINE + 1];
    size_t k = 0, runs = 0;

    if (p == NULL)
        return 0;
    for (size_t i = 0; i <= n; i++) {
        uint8_t c = i < n ? p[i] : 0;

        if (c >= 0x20 && c < 0x7f && k < sizeof line - 1) {
            line[k++] = (char)c;
            continue;
        }
        if (k >= 4) {
            line[k] = 0;
            runs++;
            if (cb != NULL)
                cb(ctx, line);
        }
        k = 0;
        if (c >= 0x20 && c < 0x7f)
            line[k++] = (char)c;
    }
    return runs;
}
