/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES:
/* Smoke test: the ops table compiles and a fake backend round-trips through it. */
#include <stdio.h>
#include <stdlib.h>
#include "tbcore_ops.h"

struct fake { uint32_t reg; };

static uint32_t f_read(void *c, uint64_t a) { (void)a; return ((struct fake *)c)->reg; }
static void f_write(void *c, uint64_t a, uint32_t v) { (void)a; ((struct fake *)c)->reg = v; }
static int f_poll(void *c, uint64_t a, uint32_t m, uint32_t w, uint32_t t)
{
	(void)t;
	return (f_read(c, a) & m) == w ? TB_OK : TB_ERR_TIMEOUT;
}
static void f_delay(void *c, uint32_t us) { (void)c; (void)us; }
static void *f_alloc(void *c, size_t n) { (void)c; return malloc(n); }
static void f_free(void *c, void *p) { (void)c; free(p); }

int main(void)
{
	struct fake f = { 0 };
	struct tb_ops ops = { &f, f_read, f_write, f_poll, f_delay, f_alloc, f_free, NULL };
	void *p;

	ops.write32(ops.ctx, 0x10, 0xa5);
	if (ops.read32(ops.ctx, 0x10) != 0xa5) return 1;
	if (ops.poll32(ops.ctx, 0x10, 0xff, 0xa5, 10) != TB_OK) return 2;
	if (ops.poll32(ops.ctx, 0x10, 0xff, 0x5a, 10) != TB_ERR_TIMEOUT) return 3;
	ops.delay_us(ops.ctx, 1);
	p = ops.alloc(ops.ctx, 16);
	if (!p) return 4;
	ops.free(ops.ctx, p);
	puts("ops_smoke ok");
	return 0;
}
