/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dbg/dbg_config.h"
#include "dbg/dbg_util.h"
#include "dbg/dbg_hw.h"
#include "dbg/dbg_region.h"

const struct dbg_cfgpage dbg_cfgpage_default = {
    .tun =
        {
#if defined(OBLINK) && defined(DWC3_OUT_CHAIN) && DWC3_OUT_CHAIN
            .out_trbs = 128, /* one chain of 1 KiB TRBs (dbg_dwc3.h DWC3_OUT_CHAIN): the same 128 KiB of buffer */
            .out_trb_size = 0x400,
#else
            .out_trbs = 8,
            .out_trb_size = 0x4000,
#endif
            .in_queue = 4, /* 4 * 0x9000 slots; the 0x58000 window cannot hold 8 */
            .cmd_wait_ms = 500,
            .ep0_stuck_ms = 1000,
            .tcp_sessions = 8,
            .tcp_rx = 0x10000,
            .tcp_tx = 0x20000,
            .seg_payload = 0x1000,
            .rto_ms = 200,
            .rto_max_ms = 2000,
            .noprogress_ms = 30000,
            .auto_ms = 500,
            .syn_log = 32,
            .replay = 0x4000,
            .mbox_timeout_ms = 5000,
            .wd_period_ms = 10,
            .main_stall_ms = 2000,
            .wdt_check_ms = 1000,
            .seq_resync = 8,
            .rsp_packet = 0x10000,
            .o_pkt_max = 1024,
        },
    /* K3: the version-reply template and the legacy header word are config data */
    .version_reply = {0, 0, 0, 0, 0, 0, 0, 0x14, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0},
    .legacy_hdr_wire = {0, 0, 0, 1},
    .debug_port = DBG_PORT_DEFAULT,
    .iova_base = DBG_IOVA_BASE_DEFAULT,
    .link = DBG_LINK_IDENT_DEFAULT,
};

static const char hex_digits[] = "0123456789abcdef";

struct out {
    char *buf;
    u32 size, len;
};

static void put(struct out *o, char c)
{
    if (o->len + 1 < o->size)
        o->buf[o->len] = c;
    o->len++;
}

static void put_str(struct out *o, const char *s, u32 n, u32 width)
{
    for (; width > n; width--)
        put(o, ' ');
    while (n--)
        put(o, *s++);
}

static void put_num(struct out *o, u64 v, u32 base, const char *prefix, u32 width, char pad)
{
    char d[20];
    u32 n = 0, w = dbg_strlen(prefix);

    do {
        d[n++] = hex_digits[v % base];
        v /= base;
    } while (v);
    for (w += n; pad == ' ' && w < width; w++)
        put(o, ' ');
    while (*prefix)
        put(o, *prefix++);
    for (; pad == '0' && w < width; w++)
        put(o, '0');
    while (n)
        put(o, d[--n]);
}

int dbg_vsnprintf(char *buf, u32 size, const char *fmt, va_list ap)
{
    struct out o = {buf, size, 0};

    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            put(&o, *fmt);
            continue;
        }
        fmt++;

        char pad = ' ';
        u32 width = 0, longs = 0;
        int prec = -1;

        if (*fmt == '0') {
            pad = '0';
            fmt++;
        }
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');
        if (fmt[0] == '.' && fmt[1] == '*') {
            prec = va_arg(ap, int);
            fmt += 2;
        }
        while (*fmt == 'l') {
            longs++;
            fmt++;
        }

        switch (*fmt) {
            case 'c': {
                char c = va_arg(ap, int);
                put_str(&o, &c, 1, width);
                break;
            }
            case 's': {
                const char *s = va_arg(ap, const char *);
                u32 n = 0;

                if (!s)
                    s = "(null)";
                while (s[n] && (prec < 0 || n < (u32)prec))
                    n++;
                put_str(&o, s, n, width);
                break;
            }
            case 'd': {
                s64 v;

                if (longs == 0)
                    v = va_arg(ap, int);
                else if (longs == 1)
                    v = va_arg(ap, long);
                else
                    v = va_arg(ap, long long);
                put_num(&o, v < 0 ? -(u64)v : (u64)v, 10, v < 0 ? "-" : "", width, pad);
                break;
            }
            case 'u':
            case 'x': {
                u64 v;

                if (longs == 0)
                    v = va_arg(ap, unsigned int);
                else if (longs == 1)
                    v = va_arg(ap, unsigned long);
                else
                    v = va_arg(ap, unsigned long long);
                put_num(&o, v, *fmt == 'u' ? 10 : 16, "", width, pad);
                break;
            }
            case 'p':
                put_num(&o, (uintptr_t)va_arg(ap, void *), 16, "0x", width, pad);
                break;
            case '%':
                put(&o, '%');
                break;
            case '\0':
                fmt--;
                break;
            default:
                put(&o, '%');
                put(&o, *fmt);
                break;
        }
    }
    if (size)
        buf[o.len < size ? o.len : size - 1] = '\0';
    return o.len;
}

int dbg_snprintf(char *buf, u32 size, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = dbg_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

_Static_assert(DBG_TRACE_HDR_OFF + sizeof(struct dbg_ring) <= DBG_VARS_OFF, "trace ring header");

/* dbg_prepare fills size and data of the target header. */
#ifdef DBG_HOST
static char trace_data[DBG_TRACE_SIZE];
static struct dbg_ring host_trace = {.size = DBG_TRACE_SIZE, .data = trace_data};
#define TRACE (&host_trace)
#else
#define TRACE ((struct dbg_ring *)(DBG_REGION_BASE + DBG_TRACE_HDR_OFF))
#endif

struct dbg_ring *dbg_trace_ring(void)
{
    return TRACE;
}

void dbg_trace(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    u32 n;

    va_start(ap, fmt);
    n = dbg_vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n > sizeof line - 2)
        n = sizeof line - 2;
    if (!n || line[n - 1] != '\n')
        line[n++] = '\n';

    u64 off = TRACE->write_off;
    for (u32 i = 0; i < n; i++)
        TRACE->data[(off + i) % TRACE->size] = line[i];
    dbg_dmb();
    TRACE->write_off = off + n;
}

u32 dbg_ring_read(const struct dbg_ring *r, u64 *cursor, char *dst, u32 max)
{
    u64 end = r->write_off;
    u64 pos = *cursor;
    u32 n = 0;

    dbg_dmb();
    /* lapped, or write_off went back (the ring was reset): resume at the oldest whole line */
    if (pos > end || end - pos > r->size) {
        pos = end > r->size ? end - r->size : 0;
        if (pos) {
            while (pos < end && r->data[pos % r->size] != '\n')
                pos++;
            if (pos < end)
                pos++;
        }
    }
    while (pos < end && n < max)
        dst[n++] = r->data[pos++ % r->size];
    *cursor = pos;
    return n;
}

void *dbg_memmove(void *d, const void *s, u32 n)
{
    u8 *dp = d;
    const u8 *sp = s;

    if (dp < sp) {
        while (n--)
            *dp++ = *sp++;
    } else {
        while (n--)
            dp[n] = sp[n];
    }
    return d;
}

u32 dbg_strlen(const char *s)
{
    u32 n = 0;

    while (s[n])
        n++;
    return n;
}

int dbg_strncmp(const char *a, const char *b, u32 n)
{
    for (; n; n--, a++, b++) {
        if (*a != *b || !*a)
            return (u8)*a - (u8)*b;
    }
    return 0;
}

int dbg_strcmp(const char *a, const char *b)
{
    return dbg_strncmp(a, b, ~0u);
}

int dbg_hex_val(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

void dbg_hex_byte(char out[2], u8 v)
{
    out[0] = hex_digits[v >> 4];
    out[1] = hex_digits[v & 15];
}

u32 dbg_crc32(u32 crc, const void *p, u64 n)
{
    static const u32 nibble[16] = {0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4,
                                   0x4db26158, 0x5005713c, 0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c,
                                   0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c};
    const u8 *b = p;

    crc = ~crc;
    while (n--) {
        crc ^= *b++;
        crc = crc >> 4 ^ nibble[crc & 15];
        crc = crc >> 4 ^ nibble[crc & 15];
    }
    return ~crc;
}
