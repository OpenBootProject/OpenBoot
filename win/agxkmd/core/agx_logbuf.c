// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_logbuf.h"

#include <string.h>

void agx_logbuf_init(struct agx_logbuf *lb, void *page, uint64_t pa)
{
    uint8_t *p = page;

    memset(p, 0, AGX_LOGBUF_PAGE);
    memcpy(p + 0x00, &(uint64_t){AGX_LOGBUF_MAGIC}, 8);
    lb->pa = pa;
    lb->count = 0;
    lb->next_seq = 0;
    lb->page = p;
}

_Bool agx_logbuf_adopt(struct agx_logbuf *lb, void *page, uint64_t pa)
{
    uint8_t *p = page;
    uint64_t magic, seq;
    uint32_t count;

    memcpy(&magic, p, 8);
    memcpy(&seq, p + 8, 8);
    memcpy(&count, p + 0x10, 4);
    if (magic != AGX_LOGBUF_MAGIC || count > AGX_LOGBUF_MAX || seq > 0xffffffffull) {
        agx_logbuf_init(lb, page, pa);
        lb->keep = 0;
        lb->keep_prefix = NULL;
        lb->ring_head = 0;
        return 0;
    }
    lb->pa = pa;
    lb->count = count;
    lb->next_seq = (uint32_t)seq;
    lb->keep = 0;
    lb->keep_prefix = NULL;
    lb->ring_head = 0;
    lb->page = p;
    return 1;
}

uint32_t agx_logbuf_copy_records(struct agx_logbuf *lb, const void *src)
{
    const uint8_t *p = src;
    uint64_t magic;
    uint32_t count, n = 0;

    memcpy(&magic, p, 8);
    memcpy(&count, p + 0x10, 4);
    if (magic != AGX_LOGBUF_MAGIC || count > AGX_LOGBUF_MAX)
        return 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *rec = p + AGX_LOGBUF_DATA_OFF + (size_t)i * AGX_LOGBUF_REC;
        uint16_t len;

        memcpy(&len, rec + 4, 2);
        if (len > AGX_LOGBUF_TEXT - 1)
            continue;
        n += agx_logbuf_append(lb, (const char *)rec + 8, len);
    }
    return n;
}

uint32_t agx_logbuf_append(struct agx_logbuf *lb, const char *text, size_t len)
{
    uint8_t *rec;
    uint16_t len16;

    if (!agx_logbuf_armed(lb))
        return 0;
    if (lb->keep_prefix != NULL && lb->keep < AGX_LOGBUF_MAX && lb->count >= AGX_LOGBUF_MAX - lb->keep) {
        size_t n = strlen(lb->keep_prefix);

        if (len < n || memcmp(text, lb->keep_prefix, n) != 0)
            return 0; /* the tail is kept for the host's own lines */
    }
    if (lb->count >= AGX_LOGBUF_MAX) {
        uint8_t *base = lb->page + AGX_LOGBUF_DATA_OFF;
        const uint32_t head = lb->ring_head;
        uint32_t move;

        if (head == 0 || head + AGX_LOGBUF_RING_DROP > AGX_LOGBUF_MAX)
            return 0; /* full: no wrapping, no overwrite, no stored dropped counter */
        move = AGX_LOGBUF_MAX - head - AGX_LOGBUF_RING_DROP;
        /* 090 ring: the oldest AGX_LOGBUF_RING_DROP records after the head go, the rest moves down */
        memmove(base + (size_t)head * AGX_LOGBUF_REC, base + (size_t)(head + AGX_LOGBUF_RING_DROP) * AGX_LOGBUF_REC, (size_t)move * AGX_LOGBUF_REC);
        memset(base + (size_t)(head + move) * AGX_LOGBUF_REC, 0, (size_t)AGX_LOGBUF_RING_DROP * AGX_LOGBUF_REC);
        lb->count = head + move;
    }
    if (len > 0 && text[len - 1] == '\n')
        len--; /* exactly one trailing newline of the DbgPrint convention */
    if (len > AGX_LOGBUF_TEXT - 1)
        len = AGX_LOGBUF_TEXT - 1;
    rec = lb->page + AGX_LOGBUF_DATA_OFF + (size_t)lb->count * AGX_LOGBUF_REC;
    memcpy(rec + 8, text, len);
    rec[8 + len] = 0;
    len16 = (uint16_t)len;
    memcpy(rec + 0, &lb->next_seq, 4);
    memcpy(rec + 4, &len16, 2);
    memset(rec + 6, 0, 2); /* the record's reserved half-word */
    lb->count++;
    lb->next_seq++;
    {
        uint32_t c = lb->count, rsv = 0;
        uint8_t *h = lb->page + 0x10;

        memcpy(h, &c, 4);
        memcpy(h + 4, &rsv, 4);
    }
    {
        const uint64_t seq64 = lb->next_seq; /* the header field is 8 bytes: copying 8 bytes from the u32 field read the next member (keep) into the high half, and a later adopt refused the page */

        memcpy(lb->page + 8, &seq64, 8);
    }
    return 1;
}

/* Keep only the records whose text starts with `prefix`, and of those only the last `last_n`, in order (moved to the front of the page, seq numbers kept). Used after an adopt so that cycle after cycle
 * the earlier instances leave a bounded tail of their own verdict lines instead of filling the 80 records. */
uint32_t agx_logbuf_trim(struct agx_logbuf *lb, const char *prefix, uint32_t last_n)
{
    uint32_t total = 0, skip, out = 0;
    const size_t n = strlen(prefix);

    if (!agx_logbuf_armed(lb))
        return 0;
    for (uint32_t i = 0; i < lb->count; i++) {
        const uint8_t *r = lb->page + AGX_LOGBUF_DATA_OFF + (size_t)i * AGX_LOGBUF_REC;

        if (memcmp(r + 8, prefix, n) == 0)
            total++;
    }
    skip = total > last_n ? total - last_n : 0;
    for (uint32_t i = 0; i < lb->count; i++) {
        const uint8_t *r = lb->page + AGX_LOGBUF_DATA_OFF + (size_t)i * AGX_LOGBUF_REC;

        if (memcmp(r + 8, prefix, n) != 0)
            continue;
        if (skip != 0) {
            skip--;
            continue;
        }
        if (out != i)
            memmove(lb->page + AGX_LOGBUF_DATA_OFF + (size_t)out * AGX_LOGBUF_REC, r, AGX_LOGBUF_REC);
        out++;
    }
    memset(lb->page + AGX_LOGBUF_DATA_OFF + (size_t)out * AGX_LOGBUF_REC, 0, (size_t)(lb->count - out) * AGX_LOGBUF_REC);
    lb->count = out;
    {
        const uint32_t rsv = 0;

        memcpy(lb->page + 0x10, &out, 4);
        memcpy(lb->page + 0x14, &rsv, 4);
    }
    return out;
}

/* 090: see agx_logbuf.h. A hit on a failure word is skipped when the count next to it is exactly zero: "0 failed" / "0 error" before it, or "fail... 0" / "error...: 0" after it. */
static _Bool word_at(const char *p, const char *w)
{
    while (*w != 0)
        if (*p++ != *w++)
            return 0;
    return 1;
}

static _Bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static _Bool zero_before(const char *text, const char *hit)
{
    /* "... 0 failed", "(0 failed)": a lone 0 and one space right before the word */
    if (hit - text < 2 || hit[-1] != ' ' || hit[-2] != '0')
        return 0;
    return hit - text == 2 || !is_digit(hit[-3]);
}

static _Bool zero_after(const char *p)
{
    while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '(' || *p == ')')
        p++; /* the rest of the word: failed, failures, error(s) */
    if (*p == ':' || *p == '=')
        p++;
    if (*p != ' ')
        return 0;
    p++;
    return *p == '0' && !is_digit(p[1]) && p[1] != 'x';
}

_Bool agx_log_is_error(const char *text)
{
    static const char *const words[] = {"FAIL", "fail", "HUNG", "error", "TDR"};

    for (const char *p = text; *p != 0; p++)
        for (unsigned k = 0; k < sizeof words / sizeof words[0]; k++)
            if (word_at(p, words[k]) && !zero_before(text, p) && !zero_after(p + strlen(words[k])))
                return 1;
    return 0;
}

size_t agx_log_stamp(char *dst, size_t cap, uint64_t ms)
{
    char dig[24];
    size_t nd = 0, n = 0, i;
    uint64_t sec = ms / 1000u;
    unsigned frac = (unsigned)(ms % 1000u);

    do {
        dig[nd++] = (char)('0' + (unsigned)(sec % 10u));
        sec /= 10u;
    } while (sec != 0 && nd < sizeof dig);
    while (nd < 5)
        dig[nd++] = ' ';
    if (cap < nd + 7)                       /* '[' + seconds + '.' + 3 digits + ']' + ' ' */
        return 0;
    dst[n++] = '[';
    for (i = nd; i > 0; i--)
        dst[n++] = dig[i - 1];
    dst[n++] = '.';
    dst[n++] = (char)('0' + frac / 100u);
    dst[n++] = (char)('0' + (frac / 10u) % 10u);
    dst[n++] = (char)('0' + frac % 10u);
    dst[n++] = ']';
    dst[n++] = ' ';
    return n;
}
