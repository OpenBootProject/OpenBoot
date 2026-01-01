// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The UMD log write buffer (agxumd_logbuf.h, INTEGRATION.md 028): one write per buffer full / flush, not one per line. */
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_logbuf.h"

struct sink { char data[1 << 20]; size_t len; unsigned calls; };

static int sink_write(void *u, const char *p, size_t n)
{
    struct sink *s = u;

    memcpy(s->data + s->len, p, n);
    s->len += n;
    s->calls++;
    return 0;
}

TEST(a_thousand_short_lines_are_written_in_a_few_buffers_in_order)
{
    static struct sink s;
    char mem[4096], line[64];
    agx_logbuf b = { mem, sizeof mem, 0, sink_write, &s, 0, 0 };
    size_t total = 0;

    memset(&s, 0, sizeof s);
    for (int i = 0; i < 1000; i++) {
        int n = snprintf(line, sizeof line, "agxumd: line %04d\n", i);

        agx_logbuf_put(&b, line, (size_t)n);
        total += (size_t)n;
    }
    CHECK(s.calls < 1000 / 100);                                 /* 1000 lines of 18 bytes in 4 KiB buffers: 5 writes, not 1000 */
    agx_logbuf_flush(&b);
    CHECK_EQ(s.len, total);
    CHECK_EQ(s.calls, b.nwrites);
    CHECK(!memcmp(s.data, "agxumd: line 0000\n", 18) && !memcmp(s.data + total - 18, "agxumd: line 0999\n", 18));
    for (int i = 0; i < 1000; i++) {
        snprintf(line, sizeof line, "agxumd: line %04d\n", i);
        CHECK(!memcmp(s.data + (size_t)i * 18, line, 18));
    }
}

TEST(a_flush_of_an_empty_buffer_writes_nothing_and_a_long_line_goes_through_in_order)
{
    static struct sink s;
    char mem[16];
    agx_logbuf b = { mem, sizeof mem, 0, sink_write, &s, 0, 0 };

    memset(&s, 0, sizeof s);
    agx_logbuf_flush(&b);
    CHECK_EQ(s.calls, 0u);
    agx_logbuf_put(&b, "abc\n", 4);
    agx_logbuf_put(&b, "0123456789abcdefghij\n", 21);           /* longer than the buffer: the buffered line first, then this one */
    CHECK_EQ(s.calls, 2u);
    CHECK(s.len == 25 && !memcmp(s.data, "abc\n0123456789abcdefghij\n", 25));
}
