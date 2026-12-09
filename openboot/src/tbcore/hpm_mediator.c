/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* hpm_mediator.c: see hpm_mediator.h. No globals, no polling, no allocation. */
#include <string.h>
#include "hpm_decode.h"
#include "hpm_mediator.h"

#define REG_INT_EVENT 0x14 /* interrupt event, 11 bytes */
#define REG_INT_MASK  0x16 /* interrupt mask, 11 bytes */
#define REG_INT_CLEAR 0x18 /* write back the bytes read */
#define REG_STATUS    0x1a /* 4 bytes (trace shows 5) */
#define REG_DATA      0x5f /* 5 bytes */

int hpm_med_port_ok(unsigned port)
{
	return port >= HPM_MED_PORT_FIRST && port <= HPM_MED_PORT_LAST;
}

static struct hpm_med_port *pp(struct hpm_med *m, unsigned port)
{
	return hpm_med_port_ok(port) ? &m->port[port - HPM_MED_PORT_FIRST] : NULL;
}

void hpm_med_init(struct hpm_med *m, const struct hpm_med_bus *bus)
{
	unsigned i;
	memset(m, 0, sizeof *m);
	m->bus = bus;
	for (i = 0; i < HPM_MED_NPORTS; i++)
		m->port[i].next_seq = 1;
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Bytes ORed into reg 0x16 for Type10 + HALType3: b0 0x07, b1 0x0d, b2 0x08, b4 0x03,
 * b6 0xc0, b7 0x21, b9 0x0b. Byte 7 is 0xa1 when a Type10 interface flag is set (raw bit 63);
 * the meaning of that flag is UNKNOWN, so we use the default 0x21. INFERRED detail: the first step of
 * editHPMInterruptMask clears byte 7 bits 0, 1, 3 before the OR (exact order of clear and OR). */
static void apple_mask_apply(uint8_t m[HPM_REG_INT_LEN])
{
	m[0] |= 0x07;
	m[1] |= 0x0d;
	m[2] |= 0x08;
	m[4] |= 0x03;
	m[6] |= 0xc0;
	m[7] = (uint8_t)((m[7] & ~0x0bu) | 0x21u);
	m[9] |= 0x0b;
}

int hpm_med_enable(struct hpm_med *m, unsigned port)
{
	struct hpm_med_port *p = pp(m, port);
	uint8_t mask[HPM_REG_INT_LEN];
	int r;
	if (!p)
		return HPM_MED_ERR_REFUSED;
	if (p->enabled)
		return TB_OK;
	r = m->bus->read_reg(m->bus->ctx, port, REG_INT_MASK, mask, HPM_REG_INT_LEN);
	if (r == HPM_MED_PENDING)
		return HPM_MED_PENDING;
	if (r != TB_OK)
		return HPM_MED_ERR_BUS;
	memcpy(p->saved_mask, mask, sizeof mask); /* the same bytes at every repeat of a pending call */
	apple_mask_apply(mask);
	r = m->bus->write_reg(m->bus->ctx, port, REG_INT_MASK, mask, HPM_REG_INT_LEN);
	if (r == HPM_MED_PENDING)
		return HPM_MED_PENDING;
	if (r != TB_OK)
		return HPM_MED_ERR_BUS;
	p->enabled = 1;
	return TB_OK;
}

int hpm_med_disable(struct hpm_med *m, unsigned port)
{
	struct hpm_med_port *p = pp(m, port);
	int r;
	if (!p)
		return HPM_MED_ERR_REFUSED;
	if (!p->enabled)
		return TB_OK;
	r = m->bus->write_reg(m->bus->ctx, port, REG_INT_MASK, p->saved_mask, HPM_REG_INT_LEN);
	if (r == HPM_MED_PENDING)
		return HPM_MED_PENDING;
	if (r != TB_OK)
		return HPM_MED_ERR_BUS;
	p->enabled = 0;
	return TB_OK;
}

static void merge(struct hpm_med_event *dst, const struct hpm_med_event *src)
{
	unsigned i;
	for (i = 0; i < HPM_REG_INT_LEN; i++)
		dst->int_raw[i] |= src->int_raw[i];
	dst->plug_count = src->plug_count;
	dst->flags |= src->flags | HPM_EV_F_COALESCED;
	dst->status_raw = src->status_raw; /* state registers: the newest read wins */
	dst->data_raw = src->data_raw;
	dst->data_n = src->data_n;
	dst->status_n = src->status_n;
}

int hpm_med_irq(struct hpm_med *m, unsigned port)
{
	struct hpm_med_port *p = pp(m, port);
	struct hpm_med_event ev;
	uint8_t ib[HPM_REG_INT_LEN], b[5];
	unsigned i, any = 0, errs = 0;
	uint32_t status_raw, data_raw, data_n;
	int r;
	if (!p)
		return HPM_MED_ERR_REFUSED;
	if (!p->enabled)
		return HPM_MED_ERR_STATE;
	/* No state of the port changes before the last bus call: a HPM_MED_PENDING return leaves it as it was, and the call is repeated (hpm_mediator.h). */
	r = m->bus->read_reg(m->bus->ctx, port, REG_INT_EVENT, ib, HPM_REG_INT_LEN);
	if (r == HPM_MED_PENDING)
		return HPM_MED_PENDING;
	if (r != TB_OK) {
		p->irq_count++;
		p->err_count++;
		return HPM_MED_ERR_BUS;
	}
	for (i = 0; i < HPM_REG_INT_LEN; i++)
		any |= ib[i];
	if (!any) {
		p->irq_count++;
		return 0; /* spurious: nothing to clear, nothing to queue */
	}
	/* Clear exactly the bytes read, never all ones; then read state. */
	r = m->bus->write_reg(m->bus->ctx, port, REG_INT_CLEAR, ib, HPM_REG_INT_LEN);
	if (r == HPM_MED_PENDING)
		return HPM_MED_PENDING;
	if (r != TB_OK) {
		p->irq_count++;
		p->err_count++;
		return HPM_MED_ERR_BUS;
	}
	memset(&ev, 0, sizeof ev);
	memcpy(ev.int_raw, ib, sizeof ib);
	status_raw = p->last_status_raw;
	r = m->bus->read_reg(m->bus->ctx, port, REG_STATUS, b, 5);
	if (r == HPM_MED_PENDING)
		return HPM_MED_PENDING;
	if (r == TB_OK) {
		status_raw = le32(b);
	} else {
		ev.flags |= HPM_EV_F_STATUS_ERR;
		errs++;
	}
	data_raw = p->last_data_raw;
	data_n = p->last_data_n;
	r = m->bus->read_reg(m->bus->ctx, port, REG_DATA, b, 5);
	if (r == HPM_MED_PENDING)
		return HPM_MED_PENDING;
	if (r == TB_OK) {
		data_raw = le32(b);
		data_n = hpm_data_status_normalise(data_raw, p->last_data_n);
	} else {
		ev.flags |= HPM_EV_F_DATA_ERR;
		errs++;
	}
	/* every transfer is done: from here the port's state is updated */
	p->irq_count++;
	p->err_count += errs;
	p->last_status_raw = status_raw;
	p->last_data_raw = data_raw;
	p->last_data_n = data_n;
	if (ib[0] & (HPM_INT_PLUG & 0xff))
		p->plug_count++; /* INFERRED: macOS "Plug Event Count" writer is UNKNOWN; we count bit 1 */
	if (ib[0] & (HPM_INT_APP & 0xff))
		ev.flags |= HPM_EV_F_REREAD;
	ev.plug_count = p->plug_count;
	ev.status_raw = p->last_status_raw;
	ev.data_raw = p->last_data_raw;
	ev.data_n = p->last_data_n;
	ev.status_n = hpm_status_normalise(ev.status_raw);

	if (p->count < HPM_MED_QDEPTH && !p->ovf_valid) {
		ev.seq = p->next_seq++;
		p->q[(p->head + p->count) % HPM_MED_QDEPTH] = ev;
		p->count++;
	} else if (p->ovf_valid) {
		merge(&p->ovf, &ev);
	} else {
		ev.seq = p->next_seq++;
		p->ovf = ev;
		p->ovf_valid = 1;
	}
	return 1;
}

int hpm_med_get(struct hpm_med *m, unsigned port, struct hpm_med_event *out)
{
	struct hpm_med_port *p = pp(m, port);
	if (!p)
		return HPM_MED_ERR_REFUSED;
	if (!p->count)
		return HPM_MED_ERR_EMPTY;
	*out = p->q[p->head];
	return TB_OK;
}

int hpm_med_ack(struct hpm_med *m, unsigned port, uint32_t seq)
{
	struct hpm_med_port *p = pp(m, port);
	if (!p)
		return HPM_MED_ERR_REFUSED;
	if (seq >= p->next_seq)
		return TB_ERR_INVAL; /* never issued */
	/* The overflow slot is not visible yet, so it cannot be acked. */
	if (p->ovf_valid && seq >= p->ovf.seq)
		return TB_ERR_INVAL;
	while (p->count && p->q[p->head].seq <= seq) {
		p->head = (p->head + 1) % HPM_MED_QDEPTH;
		p->count--;
	}
	if (p->ovf_valid && p->count < HPM_MED_QDEPTH) {
		p->q[(p->head + p->count) % HPM_MED_QDEPTH] = p->ovf;
		p->count++;
		p->ovf_valid = 0;
	}
	return TB_OK;
}

unsigned hpm_med_pending(const struct hpm_med *m, unsigned port)
{
	const struct hpm_med_port *p;
	if (!hpm_med_port_ok(port))
		return 0;
	p = &m->port[port - HPM_MED_PORT_FIRST];
	return p->count + (p->ovf_valid ? 1u : 0u);
}

uint32_t hpm_med_plug_count(const struct hpm_med *m, unsigned port)
{
	return hpm_med_port_ok(port) ? m->port[port - HPM_MED_PORT_FIRST].plug_count : 0;
}

/* Registers macOS reads on an event. 0x14 / 0x16 / 0x18 are the mediator's own. */
int hpm_med_reg_read_allowed(uint8_t reg)
{
	static const uint8_t ok[] = { 0x01, 0x03, 0x0f, 0x1a, 0x20, 0x28, 0x29, 0x2d, 0x40,
				      0x47, 0x48, 0x49, 0x4a, 0x4f, 0x5e, 0x5f };
	unsigned i;
	for (i = 0; i < sizeof ok; i++)
		if (ok[i] == reg)
			return 1;
	return 0;
}

#define CC(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

/* SSPS, SCfg, DRST: constants of the reference system. */
int hpm_med_cmd_allowed(unsigned port, uint32_t fourcc)
{
	if (!hpm_med_port_ok(port))
		return 0;
	return fourcc == CC('S', 'S', 'P', 'S') || fourcc == CC('S', 'C', 'f', 'g') ||
	       fourcc == CC('D', 'R', 'S', 'T');
}

int hpm_med_read(struct hpm_med *m, unsigned port, uint8_t reg, uint8_t *buf, unsigned len)
{
	if (!hpm_med_port_ok(port) || !hpm_med_reg_read_allowed(reg))
		return HPM_MED_ERR_REFUSED;
	return m->bus->read_reg(m->bus->ctx, port, reg, buf, len) == TB_OK ? TB_OK : HPM_MED_ERR_BUS;
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

/* Find " key=" and decode exactly `n` bytes of hex after it (field must end at a space or EOL). */
static int field_hex(const char *line, const char *key, uint8_t *out, unsigned n)
{
	const char *p = strstr(line, key);
	unsigned i;
	if (!p)
		return TB_ERR_INVAL;
	p += strlen(key);
	for (i = 0; i < n; i++) {
		int h = hexval(p[2 * i]), l = h < 0 ? -1 : hexval(p[2 * i + 1]);
		if (h < 0 || l < 0)
			return TB_ERR_INVAL;
		out[i] = (uint8_t)(h << 4 | l);
	}
	if (p[2 * n] != '\0' && p[2 * n] != ' ' && p[2 * n] != '\n' && p[2 * n] != '\r')
		return TB_ERR_INVAL;
	return TB_OK;
}

int hpm_med_parse_trace(const char *line, struct hpm_trace *o)
{
	const char *p = strstr(line, "hpm: trace #");
	unsigned v = 0, nd = 0;
	uint8_t pw;
	const char *md;
	memset(o, 0, sizeof *o);
	if (!p)
		return TB_ERR_INVAL;
	for (p += 12; *p >= '0' && *p <= '9'; p++, nd++)
		v = v * 10 + (unsigned)(*p - '0');
	if (!nd)
		return TB_ERR_INVAL;
	o->seq = v;
	/* pwr=0x00 */
	p = strstr(line, " pwr=0x");
	if (!p || hexval(p[7]) < 0 || hexval(p[8]) < 0)
		return TB_ERR_INVAL;
	pw = (uint8_t)(hexval(p[7]) << 4 | hexval(p[8]));
	o->pwr = pw;
	if (field_hex(line, " int=", o->int_raw, HPM_REG_INT_LEN) || field_hex(line, " status=", o->status, 5) ||
	    field_hex(line, " data=", o->data, 5))
		return TB_ERR_INVAL;
	md = strstr(line, " mode=");
	if (!md || md[6] == '\0' || md[7] == '\0' || md[8] == '\0' || md[9] == '\0')
		return TB_ERR_INVAL;
	memcpy(o->mode, md + 6, 4);
	return TB_OK;
}
