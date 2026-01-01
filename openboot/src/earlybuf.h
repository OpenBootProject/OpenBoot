/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* A bounded buffer for the console bytes written before the lifeline log address is known (device-config phase 0, A1).
 * Pure: no globals, no heap, no printf. It never overruns and never blocks: what does not fit is counted and reported when the buffer is flushed. */
#ifndef EARLYBUF_H
#define EARLYBUF_H

#include "types.h"

#define EARLYBUF_SIZE 2048

struct earlybuf {
    u32 len;     /* bytes kept in data */
    u32 dropped; /* bytes that did not fit since the last drain */
    char data[EARLYBUF_SIZE];
};

void earlybuf_init(struct earlybuf *b);
/* Append n bytes; the part that does not fit is counted in dropped. NULL buffer or data: ignored. */
void earlybuf_put(struct earlybuf *b, const void *p, size_t n);
/* Hand the kept bytes to sink, then a one-line notice if bytes were dropped, and empty the buffer. The buffer is emptied BEFORE the sink runs, so a
 * write the sink itself causes lands in the next drain instead of looping. Returns the number of kept bytes handed over (the notice not counted). */
size_t earlybuf_drain(struct earlybuf *b, void (*sink)(const void *p, size_t n));

#endif
