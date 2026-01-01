// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "agx_dsm.h"

/* acpiioct.h:471-472, :517-521 [PROVEN] */
#define SIG_IN_COMPLEX 0x43696541u /* 'CieA' */
#define SIG_OUT        0x426f6541u /* 'BoeA' */
#define NAME_DSM       0x4d53445fu /* (ULONG)('MSD_') [INFERRED convention] */
#define ARG_INTEGER 0u
#define ARG_BUFFER  2u
#define ARG_PACKAGE 3u
#define HDR_IN  16u /* Signature, MethodNameAsUlong, Size, ArgumentCount */
#define HDR_OUT 12u /* Signature, Length, Count */

const uint8_t agx_dsm_uuid[16] = {0x6a, 0x16, 0x54, 0xb9, 0x11, 0x92, 0xdc, 0x4c, 0x90, 0x67, 0xcb, 0xfb, 0x6b, 0xa8, 0x02, 0x48};

static void le16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void le32(uint8_t *p, uint32_t v)
{
    le16(p, v);
    le16(p + 2, v >> 16);
}

static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | rd16(p + 2) << 16; }

static uint64_t rd64(const uint8_t *p)
{
    uint64_t v = 0;

    for (int i = 7; i >= 0; i--)
        v = v << 8 | p[i];
    return v;
}

size_t agx_dsm_build_input(uint8_t *buf, size_t cap, uint32_t function, unsigned nargs)
{
    size_t total;

    if (!buf || (nargs != 3 && nargs != 4))
        return 0;
    total = nargs == 4 ? AGX_DSM_IN_BYTES_4ARGS : AGX_DSM_IN_BYTES_3ARGS;
    if (cap < total)
        return 0;
    memset(buf, 0, total); /* the padding of the empty PACKAGE entry stays zero */
    le32(buf + 0, SIG_IN_COMPLEX);
    le32(buf + 4, NAME_DSM);
    le32(buf + 8, (uint32_t)(total - HDR_IN)); /* Size: the Argument array only */
    le32(buf + 12, nargs);
    le16(buf + 16, ARG_BUFFER); /* Arg0: the UUID, stride 4 + 16 */
    le16(buf + 18, 16);
    memcpy(buf + 20, agx_dsm_uuid, 16);
    le16(buf + 36, ARG_INTEGER); /* Arg1: revision, a 32-bit ULONG, stride 8 */
    le16(buf + 38, 4);
    le32(buf + 40, AGX_DSM_REVISION);
    le16(buf + 44, ARG_INTEGER); /* Arg2: function index */
    le16(buf + 46, 4);
    le32(buf + 48, function);
    if (nargs == 4) {
        le16(buf + 52, ARG_PACKAGE); /* Arg3: empty package, DataLength 0; the entry is 4 + max(4, 0) bytes (U-G4-1: descriptor layout UNRESOLVED) */
        le16(buf + 54, 0);
    }
    return total;
}

/* The checks of both replies, in order; each returns the name of the first one that failed, NULL when all hold. The envelope checks are
 * the signature, then a Length that covers `need` bytes and fits the buffer, then Count 1. Only reads inside out[0..len). */
static const char *envelope_why(const uint8_t *out, size_t len, size_t need)
{
    uint32_t length;

    if (!out || len < HDR_OUT)
        return "short";
    if (rd32(out) != SIG_OUT)
        return "sig";
    length = rd32(out + 4);
    if (length > len || length < need)
        return "length";
    if (rd32(out + 8) != 1)
        return "count";
    return NULL;
}

static const char *query_why(const uint8_t *out, size_t len, uint64_t *mask)
{
    uint32_t type, dl;
    uint64_t m = 0;
    size_t stride;
    const char *why;

    if (!out || len < HDR_OUT + 4)
        return "short";
    if (rd32(out) != SIG_OUT)
        return "sig";
    type = rd16(out + HDR_OUT);
    dl = rd16(out + HDR_OUT + 2);
    if (type != ARG_INTEGER && type != ARG_BUFFER)
        return "type";
    if (type == ARG_INTEGER ? dl != 4 : (dl < 1 || dl > 8))
        return "datalength";
    stride = 4u + (dl > 4 ? dl : 4u);
    why = envelope_why(out, len, HDR_OUT + stride);
    if (why)
        return why;
    for (uint32_t i = dl; i > 0; i--)
        m = m << 8 | out[HDR_OUT + 4 + i - 1];
    if (mask)
        *mask = m;
    return (m & 3u) == 3u ? NULL : "bits";
}

static const char *regions_why(const uint8_t *out, size_t len)
{
    const char *why = envelope_why(out, len, AGX_DSM_OUT_REGIONS_BYTES);

    if (why)
        return why;
    if (rd16(out + HDR_OUT) != ARG_BUFFER)
        return "type";
    if (rd16(out + HDR_OUT + 2) != AGX_DSM_REGIONS_DATA_BYTES)
        return "datalength";
    return NULL;
}

static const char *gfx1_ro_why(const uint8_t *out, size_t len)
{
    const char *why = envelope_why(out, len, AGX_DSM_OUT_GFX1_RO_BYTES);

    if (why)
        return why;
    if (rd16(out + HDR_OUT) != ARG_BUFFER)
        return "type";
    if (rd16(out + HDR_OUT + 2) != AGX_DSM_GFX1_RO_DATA_BYTES)
        return "datalength";
    return NULL;
}

static const char *telem_why(const uint8_t *out, size_t len)
{
    const char *why = envelope_why(out, len, AGX_DSM_OUT_TELEM_BYTES);

    if (why)
        return why;
    if (rd16(out + HDR_OUT) != ARG_BUFFER)
        return "type";
    if (rd16(out + HDR_OUT + 2) != AGX_DSM_TELEM_DATA_BYTES)
        return "datalength";
    return NULL;
}

agx_status agx_dsm_parse_query(const uint8_t *out, size_t len, uint64_t *mask)
{
    return query_why(out, len, mask) ? AGX_EINVAL : AGX_OK;
}

agx_status agx_dsm_parse_regions(const uint8_t *out, size_t len, struct agx_regions *r)
{
    if (!r)
        return AGX_EINVAL;
    memset(r, 0, sizeof *r);
    if (regions_why(out, len))
        return AGX_EINVAL;
    for (unsigned i = 0; i < AGX_REGIONS; i++) {
        r->base[i] = rd64(out + HDR_OUT + 4 + 16 * i);
        r->size[i] = rd64(out + HDR_OUT + 4 + 16 * i + 8);
    }
    r->present = 1;
    return AGX_OK;
}

agx_status agx_dsm_parse_gfx1_ro(const uint8_t *out, size_t len, struct agx_regions *r)
{
    uint64_t base, size;

    if (!r)
        return AGX_EINVAL;
    r->gfx1_ro_base = r->gfx1_ro_size = 0;
    r->gfx1_ro_present = 0;
    if (gfx1_ro_why(out, len))
        return AGX_EINVAL;
    base = rd64(out + HDR_OUT + 4);
    size = rd64(out + HDR_OUT + 4 + 8);
    if (base == 0 && size == 0)
        return AGX_OK; /* the FD has no gfx1 shared-ro region: not an error */
    if (base == 0 || size == 0 || (base & (AGX_DSM_GFX1_RO_ALIGN - 1)) || (size & (AGX_DSM_GFX1_RO_ALIGN - 1)) || base + size < base)
        return AGX_EINVAL;
    r->gfx1_ro_base = base;
    r->gfx1_ro_size = size;
    r->gfx1_ro_present = 1;
    return AGX_OK;
}

agx_status agx_dsm_parse_telem(const uint8_t *out, size_t len, struct agx_regions *r)
{
    uint64_t base, size;

    if (!r)
        return AGX_EINVAL;
    r->telem_base = r->telem_size = 0;
    r->telem_present = 0;
    if (telem_why(out, len))
        return AGX_EINVAL;
    base = rd64(out + HDR_OUT + 4);
    size = rd64(out + HDR_OUT + 4 + 8);
    if (base == 0 && size == 0)
        return AGX_OK; /* no window in this image: not an error */
    if (base == 0 || size != AGX_DSM_TELEM_SIZE || (base & (AGX_DSM_TELEM_SIZE - 1)) || base + size < base)
        return AGX_EINVAL;
    r->telem_base = base;
    r->telem_size = size;
    r->telem_present = 1;
    return AGX_OK;
}

/* HWQ-A16 answer lines: the raw reply, whatever the status, every read inside outsz */
static void log_reply(agx_os *os, uint32_t fn, unsigned nargs, int32_t st, const uint8_t *out, uint32_t outsz)
{
    if (outsz < 16)
        return;
    agx_log(os, "agx: dsm fn=%u args=%u sig=0x%x len=%u cnt=%u t0=%u l0=%u\n", (unsigned)fn, nargs, (unsigned)rd32(out), (unsigned)rd32(out + 4),
            (unsigned)rd32(out + 8), (unsigned)rd16(out + 12), (unsigned)rd16(out + 14));
    if (st < 0)
        return;
    if (fn == AGX_DSM_FN_QUERY) {
        uint32_t dl = rd16(out + 14), n = dl > 8 ? 8 : dl;

        if (n > outsz - 16)
            n = outsz - 16;
        for (uint32_t i = 0; i < n; i++)
            agx_log(os, "agx: dsm fn=0 bits b%u=%u\n", (unsigned)i, (unsigned)out[16 + i]);
    } else if (fn == AGX_DSM_FN_GFX1_RO) {
        if (outsz >= 32)
            agx_log(os, "agx: dsm fn=2 r0 base 0x%llx size 0x%llx\n", (unsigned long long)rd64(out + 16), (unsigned long long)rd64(out + 24));
    } else if (fn == AGX_DSM_FN_TELEM) {
        if (outsz >= 32)
            agx_log(os, "agx: dsm fn=3 r0 base 0x%llx size 0x%llx\n", (unsigned long long)rd64(out + 16), (unsigned long long)rd64(out + 24));
    } else if (fn == AGX_DSM_FN_REGIONS) {
        for (unsigned i = 0; i < AGX_REGIONS && 16u + 16u * (i + 1) <= outsz; i++)
            agx_log(os, "agx: dsm fn=1 r%u base 0x%llx size 0x%llx\n", i, (unsigned long long)rd64(out + 16 + 16 * i),
                    (unsigned long long)rd64(out + 16 + 16 * i + 8));
    }
}

/* one evaluation; the reply lands in out (zeroed first) */
static int32_t eval_once(agx_os *os, agx_dsm_eval_fn eval, void *ctx, uint32_t fn, unsigned nargs, uint8_t *out, uint32_t outsz)
{
    uint64_t inbuf[8]; /* 64 bytes, 8-aligned: the largest image is 60 */
    size_t n = agx_dsm_build_input((uint8_t *)inbuf, sizeof inbuf, fn, nargs);
    int32_t st;

    memset(out, 0, outsz);
    if (n == 0)
        return -1; /* cannot happen: nargs is 3 or 4 and the buffer holds 64 bytes */
    st = eval(ctx, (uint8_t *)inbuf, (uint32_t)n, out, outsz);
    agx_log(os, "agx: dsm fn=%u args=%u status=0x%x\n", (unsigned)fn, nargs, (unsigned)st);
    log_reply(os, fn, nargs, st, out, outsz);
    return st;
}

agx_status agx_dsm_fetch(agx_os *os, agx_dsm_eval_fn eval, void *ctx, struct agx_regions *r)
{
    uint64_t qbuf[AGX_DSM_OUT_QUERY_BYTES / 8], rbuf[AGX_DSM_OUT_REGIONS_BYTES / 8], gbuf[AGX_DSM_OUT_GFX1_RO_BYTES / 8], tbuf[AGX_DSM_OUT_TELEM_BYTES / 8];
    uint64_t mask = 0;
    unsigned nargs = 4;
    int32_t st;
    const char *why;

    if (!os || !eval || !r)
        return AGX_EINVAL;
    memset(r, 0, sizeof *r);
    st = eval_once(os, eval, ctx, AGX_DSM_FN_QUERY, nargs, (uint8_t *)qbuf, sizeof qbuf);
    if (st < 0) {
        nargs = 3; /* U-G4-5: whether Windows accepts a missing Arg3 is not documented */
        st = eval_once(os, eval, ctx, AGX_DSM_FN_QUERY, nargs, (uint8_t *)qbuf, sizeof qbuf);
    }
    if (st < 0)
        return AGX_EIO;
    why = query_why((const uint8_t *)qbuf, sizeof qbuf, &mask);
    if (why) {
        agx_log(os, "agx: dsm query reply rejected (%s, mask 0x%llx)\n", why, (unsigned long long)mask);
        return AGX_EINVAL;
    }
    st = eval_once(os, eval, ctx, AGX_DSM_FN_REGIONS, nargs, (uint8_t *)rbuf, sizeof rbuf);
    if (st < 0)
        return AGX_EIO;
    why = regions_why((const uint8_t *)rbuf, sizeof rbuf);
    if (why)
        agx_log(os, "agx: dsm regions reply rejected (%s)\n", why);
    st = agx_dsm_parse_regions((const uint8_t *)rbuf, sizeof rbuf, r);
    if (st != AGX_OK)
        return st;
    /* task H: the gfx1 shared-ro pair. Its failure is not the table's failure. An older FD (no bit 2) skips it exactly as before. */
    if ((mask & AGX_DSM_QUERY_BIT_GFX1_RO) != 0 && eval_once(os, eval, ctx, AGX_DSM_FN_GFX1_RO, nargs, (uint8_t *)gbuf, sizeof gbuf) >= 0) {
        why = gfx1_ro_why((const uint8_t *)gbuf, sizeof gbuf);
        if (why) {
            agx_log(os, "agx: dsm gfx1-ro reply rejected (%s)\n", why);
        } else if (agx_dsm_parse_gfx1_ro((const uint8_t *)gbuf, sizeof gbuf, r) != AGX_OK) {
            agx_log(os, "agx: dsm gfx1-ro pair rejected (not a 16 KiB aligned non-wrapping pair)\n");
        } else if (r->gfx1_ro_present) {
            agx_log(os, "agx: dsm fn=2 gfx1-ro base 0x%llx size 0x%llx\n", (unsigned long long)r->gfx1_ro_base, (unsigned long long)r->gfx1_ro_size);
        } else {
            agx_log(os, "agx: dsm fn=2 gfx1-ro none (the FD reports no region)\n");
        }
    }
    /* SMC_TELEM: the telemetry window. Same rule: its failure is never the table's failure. */
    if ((mask & AGX_DSM_QUERY_BIT_TELEM) != 0 && eval_once(os, eval, ctx, AGX_DSM_FN_TELEM, nargs, (uint8_t *)tbuf, sizeof tbuf) >= 0) {
        why = telem_why((const uint8_t *)tbuf, sizeof tbuf);
        if (why) {
            agx_log(os, "agx: dsm telem reply rejected (%s)\n", why);
        } else if (agx_dsm_parse_telem((const uint8_t *)tbuf, sizeof tbuf, r) != AGX_OK) {
            agx_log(os, "agx: dsm telem pair rejected (not a 4 KiB aligned 0x1000 window)\n");
        } else if (r->telem_present) {
            agx_log(os, "agx: dsm fn=3 telem base 0x%llx size 0x%llx\n", (unsigned long long)r->telem_base, (unsigned long long)r->telem_size);
        } else {
            agx_log(os, "agx: dsm fn=3 telem none (the image serves no window)\n");
        }
    }
    return AGX_OK;
}
