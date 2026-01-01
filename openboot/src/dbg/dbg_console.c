/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "dbg/dbg_console.h"
#include "dbg/dbg_hw.h"
#include "dbg/dbg_util.h"

#define RUN      256 /* bytes moved per tick */
#define MARK_MAX 48  /* "\n[dbg] lost 18446744073709551615 bytes\n" is 41 */

void dbg_console_init(struct dbg_console *c, const volatile lifeline_log_t *ring)
{
    *c = (struct dbg_console){.ring = ring};
}

/* The writer is another core: invalidate the data about to be read, wrapping with the ring. */
static void civac_data(const volatile lifeline_log_t *ring, u64 pos, u64 n)
{
    u64 first = LIFELINE_LOG_DATA - pos % LIFELINE_LOG_DATA;

    first = n < first ? n : first;
    dbg_dc_civac((const void *)&ring->data[pos % LIFELINE_LOG_DATA], first);
    if (n > first)
        dbg_dc_civac((const void *)ring->data, n - first);
}

/* The cursor fell more than a ring behind the writer, or the writer's count went back (the ring was
 * reset). Say so on a line of its own, then resume at the oldest whole line. Returns the marker's
 * length, which the caller made room for. */
static u32 resync(struct dbg_console *c, const struct dbg_ring *view, struct dbg_chan *ch0)
{
    const char *eol = c->mid_line ? "\n" : "";
    u64 was = c->cursor;
    char mark[MARK_MAX];
    u32 len;

    civac_data(c->ring, 0, LIFELINE_LOG_DATA);
    dbg_ring_read(view, &c->cursor, mark, 0); /* moves the cursor, reads nothing */
    if (was > view->write_off)
        len = dbg_snprintf(mark, sizeof mark, "%s[dbg] log reset\n", eol);
    else
        len = dbg_snprintf(mark, sizeof mark, "%s[dbg] lost %lu bytes\n", eol, c->cursor - was);
    dbg_chan_write(ch0, mark, len);
    c->mid_line = false;
    return len;
}

static void stream(struct dbg_console *c, struct dbg_chan *ch0)
{
    u32 room = dbg_chan_tx_space(ch0), max, n;
    struct dbg_ring view;
    char buf[RUN];
    u64 end;

    if (!room)
        return;
    dbg_dc_civac((const void *)c->ring, LIFELINE_LOG_HDR);
    end = c->ring->write_off;
    if (end == c->cursor)
        return;
    view = (struct dbg_ring){.write_off = end, .size = LIFELINE_LOG_DATA, .data = (char *)c->ring->data};
    if (c->cursor > end || end - c->cursor > LIFELINE_LOG_DATA) {
        if (room < MARK_MAX) /* the marker goes out whole, the cursor waits for room */
            return;
        room -= resync(c, &view, ch0);
    }
    max = room < RUN ? room : RUN;
    if (!max || c->cursor == end)
        return;
    civac_data(c->ring, c->cursor, end - c->cursor < max ? end - c->cursor : max);
    n = dbg_ring_read(&view, &c->cursor, buf, max);
    dbg_chan_write(ch0, buf, n);
    c->mid_line = buf[n - 1] != '\n';
}

/* The last wanted byte arrived: one line on the console, on a line of its own like the resync marker, so a host that
 * only reads channel 0 (hw-run's --until) sees the count, the CRC and the time without a monitor command. It goes
 * out whole or not at all. */
static void sink_done_line(struct dbg_console *c, struct dbg_chan *ch0)
{
    const struct dbg_console_sink *s = &c->sink;
    char line[MARK_MAX + 48];
    u32 len = dbg_snprintf(line, sizeof line, "%s[dbg] sink done ch=0 got=%u crc=0x%08x ms=%lu\n",
                           c->mid_line ? "\n" : "", s->got, s->crc, (s->last - s->first) / dbg_ticks_per_ms());

    if (len > dbg_chan_tx_space(ch0))
        return;
    dbg_chan_write(ch0, line, len);
    c->mid_line = false;
}

/* Checks n more bytes against the `count` pattern; the first of them is byte s->got of the stream. */
static void sink_count(struct dbg_console_sink *s, const u8 *p, u32 n)
{
    for (u32 i = 0; i < n; i++) {
        u32 pos = s->got + i;

        if (s->bad_words && s->ctx_n < DBG_CONSOLE_SINK_CTX)
            s->ctx[s->ctx_n++] = p[i];
        s->word |= (u32)p[i] << (pos % 4 * 8);
        if (pos % 4 != 3)
            continue;
        if (s->word != pos / 4) {
            if (!s->bad_words) {
                s->first_bad = pos - 3;
                s->first_want = pos / 4;
                s->first_got = s->word;
                for (u32 j = 0; j < 4; j++)
                    s->ctx[j] = s->word >> (8 * j);
                s->ctx_n = 4;
            }
            s->bad_words++;
        }
        s->word = 0;
    }
}

/* The host's bytes go to the sink while it is armed and take it to DONE at the last wanted byte; the bytes
 * after that are the console's to drop, so at most want - got are read while armed. */
static void drain_host_input(struct dbg_console *c, struct dbg_chan *ch0)
{
    struct dbg_console_sink *s = &c->sink;
    u8 in[RUN];
    u32 n;

    for (;;) {
        u32 max = sizeof in;

        if (s->state == DBG_CONSOLE_SINK_ARMED && s->want - s->got < max)
            max = s->want - s->got;
        n = dbg_chan_read(ch0, in, max);
        if (!n)
            return;
        if (s->state != DBG_CONSOLE_SINK_ARMED) {
            c->host_in_dropped += n;
            continue;
        }
        s->last = dbg_now();
        if (!s->got)
            s->first = s->last;
        s->crc = dbg_crc32(s->crc, in, n);
        if (s->pattern == DBG_CONSOLE_SINK_PATTERN_COUNT)
            sink_count(s, in, n);
        s->got += n;
        if (s->got == s->want) {
            s->state = DBG_CONSOLE_SINK_DONE;
            ch0->wspace = DBG_CHAN_WSPACE_DEFAULT; /* the blast is over: the channel is word-safe again */
            sink_done_line(c, ch0);
        }
    }
}

void dbg_console_tick(struct dbg_console *c, struct dbg_chan *ch0)
{
    drain_host_input(c, ch0);
    if (c->ring)
        stream(c, ch0);
}

bool dbg_console_caught_up(const struct dbg_console *c)
{
    if (!c->ring)
        return true;
    dbg_dc_civac((const void *)c->ring, LIFELINE_LOG_HDR); /* the writer is another core */
    return c->cursor == c->ring->write_off;
}

bool dbg_console_notice(struct dbg_console *c, struct dbg_chan *ch0, const char *text)
{
    char line[MARK_MAX + 112];
    u32 len = dbg_snprintf(line, sizeof line, "%s%s\n", c->mid_line ? "\n" : "", text);

    if (len >= sizeof line || len > dbg_chan_tx_space(ch0))
        return false;
    dbg_chan_write(ch0, line, len);
    c->mid_line = false;
    return true;
}

void dbg_console_reset(struct dbg_console *c, struct dbg_chan *ch0)
{
    dbg_chan_tx_drop(ch0, dbg_chan_tx_avail(ch0));
    c->cursor = 0;
    c->mid_line = false;
}

u64 dbg_console_reset_tail(struct dbg_console *c, struct dbg_chan *ch0, u32 max)
{
    u64 end, start;

    dbg_chan_tx_drop(ch0, dbg_chan_tx_avail(ch0));
    c->mid_line = false;
    c->cursor = 0;
    if (!c->ring)
        return 0;
    dbg_dc_civac((const void *)c->ring, LIFELINE_LOG_HDR);
    end = c->ring->write_off;
    start = end > max ? end - max : 0;
    if (start && end - start > LIFELINE_LOG_DATA) /* a ring smaller than the wish: from the oldest byte there is */
        start = end - LIFELINE_LOG_DATA;
    if (start) { /* begin on a whole line: skip to just after the next newline within one run */
        u64 n = end - start < RUN ? end - start : RUN;

        civac_data(c->ring, start, n);
        for (u64 i = 0; i < n; i++) {
            if (c->ring->data[(start + i) % LIFELINE_LOG_DATA] == '\n') {
                start += i + 1;
                break;
            }
        }
    }
    c->cursor = start;
    return start;
}
