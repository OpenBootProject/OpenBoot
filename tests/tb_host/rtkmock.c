/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include <string.h>
#include "rtkmock.h"

static void out_push(struct rkm *m, uint8_t ep, uint64_t m0)
{
	if (m->out_n >= RKM_Q) { m->overruns++; return; }
	m->out[(m->out_h + m->out_n) % RKM_Q].m0 = m0;
	m->out[(m->out_h + m->out_n) % RKM_Q].ep = ep;
	m->out_n++;
}

static void consume(struct rkm *m, struct rkm_msg ap)
{
	const struct rkm_step *s;
	int i;

	m->consumed++;
	m->last_ap = ap;
	if (m->pos >= m->nscript) { if (!m->mismatches) m->first_mismatch = m->pos; m->mismatches++; return; }
	s = &m->script[m->pos];
	if (s->ap.m0 != ap.m0 || s->ap.ep != ap.ep) {
		if (!m->mismatches) m->first_mismatch = m->pos;
		m->mismatches++;
	}
	m->pos++;
	for (i = 0; i < s->nrep; i++) out_push(m, s->rep[i].ep, s->rep[i].m0);
}

void rkm_release(struct rkm *m)
{
	unsigned i, n = m->in_n;
	struct rkm_msg tmp[RKM_Q];

	memcpy(tmp, m->in, sizeof tmp);
	m->in_n = 0;
	m->hold = 0;
	for (i = 0; i < n; i++) consume(m, tmp[i]);
}

static int full(const struct rkm *m) { return m->in_n >= m->depth; }
static int out_empty(const struct rkm *m) { return m->out_n == 0 && !m->sticky_out; }

static uint32_t m_read32(void *ctx, uint64_t a)
{
	struct rkm *m = ctx;
	m->reads++;
	if (a == m->run_addr) return m->run_reg;
	if (a == m->base + 0x110) return full(m) ? 0x10000 : 0;
	if (a == m->base + 0x114) return out_empty(m) ? 0x20000 : 0;
	if (a == m->base + 0x830) return m->out_n ? (uint32_t)m->out[m->out_h].m0 : 0;
	if (a == m->base + 0x834) return m->out_n ? (uint32_t)(m->out[m->out_h].m0 >> 32) : 0;
	if (a == m->base + 0x838) {
		uint32_t v = m->out_n ? m->out[m->out_h].ep : 0;
		if (m->out_n) { m->out_h = (m->out_h + 1) % RKM_Q; m->out_n--; }
		return v;
	}
	m->bad_access++;
	return 0xdeadbeef;
}

static void m_write32(void *ctx, uint64_t a, uint32_t v)
{
	struct rkm *m = ctx;
	m->writes++;
	if (a == m->run_addr) { m->run_writes++; return; }
	if (a == m->base + 0x800) { m->lo = v; return; }
	if (a == m->base + 0x804) { m->hi = v; return; }
	if (a == m->base + 0x808) {
		struct rkm_msg msg;
		msg.m0 = ((uint64_t)m->hi << 32) | m->lo;
		msg.ep = (uint8_t)v;
		if (full(m)) { m->overruns++; return; }
		if (m->hold) { m->in[m->in_n++] = msg; return; }
		consume(m, msg);
		return;
	}
	m->bad_access++;
}

static int m_poll32(void *ctx, uint64_t a, uint32_t mask, uint32_t want, uint32_t to)
{
	struct rkm *m = ctx;
	(void)to;
	m->polls++;
	return (m_read32(ctx, a) & mask) == want ? TB_OK : TB_ERR_TIMEOUT;
}

void rkm_init(struct rkm *m, uint64_t base, unsigned depth)
{
	memset(m, 0, sizeof *m);
	m->base = base;
	m->depth = depth;
	m->ops.ctx = m;
	m->ops.read32 = m_read32;
	m->ops.write32 = m_write32;
	m->ops.poll32 = m_poll32;
}

void rkm_add(struct rkm *m, struct rkm_msg ap, int nrep, const struct rkm_msg *rep)
{
	struct rkm_step *s = &m->script[m->nscript++];
	int i;
	s->ap = ap;
	s->nrep = nrep;
	for (i = 0; i < nrep; i++) s->rep[i] = rep[i];
}

void rkm_push(struct rkm *m, uint8_t ep, uint64_t m0) { out_push(m, ep, m0); }
int rkm_irq_outbox(const struct rkm *m) { return m->out_n != 0; }
int rkm_irq_inbox(const struct rkm *m) { return m->inbox_armed && m->in_n == 0; }
unsigned rkm_pending_out(const struct rkm *m) { return m->out_n; }
