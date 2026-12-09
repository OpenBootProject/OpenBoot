/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbmon.c: bring-up monitor, read-only commands (see tbmon.h). C99, no globals, no libc formatting, no waits.
 *
 * Source of every address: the ADT PMGR power-state records of the machine; the ACIO firmware segment addresses are the
 * preloaded segments (port 2 PROVEN; port 3 "same layout", INFERRED for the __DATA offset).
 */
#include "tbmon.h"
#include "tbsvc_allow.h"
#include "../tbcore/hpm_decode.h"

#define PMGR_RECONFIG_REG 0x280620060ULL /* CIO reconfig register (PROVEN); busy bit of CIOn = 1 << (2n+1) */
#define PS_ON_MASK 0xffu                 /* TARGET and ACTUAL both 0xf = on (tb_pmgr_ps.h) */
#define PS_FLAGS_MASK 0x3ffu             /* low byte + sticky bits 8 / 9 as printed in H1 / H4a */

/* A string builder over the caller's buffer. */
struct sb {
	char *p;
	size_t cap, len;
	int over;
};

static void sb_ch(struct sb *s, char c)
{
	if (s->len + 1 < s->cap)
		s->p[s->len] = c;
	else
		s->over = 1;
	s->len++;
}
static void sb_str(struct sb *s, const char *t)
{
	while (*t)
		sb_ch(s, *t++);
}
/* "0x" and exactly `digits` lowercase hex digits (digits 1..16), or the minimum when digits == 0. */
static void sb_hex(struct sb *s, uint64_t v, unsigned digits)
{
	unsigned n = 1, i;
	uint64_t t = v;

	while (t >>= 4)
		n++;
	if (digits > n)
		n = digits;
	sb_str(s, "0x");
	for (i = n; i-- > 0;)
		sb_ch(s, "0123456789abcdef"[i < 16 ? (v >> (4 * i)) & 0xf : 0]);
}
static void sb_dec(struct sb *s, uint32_t v)
{
	char b[10];
	unsigned n = 0;

	do {
		b[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (n)
		sb_ch(s, b[--n]);
}
static int sb_done(struct sb *s, int rc)
{
	if (s->cap) {
		size_t at = s->len < s->cap ? s->len : s->cap - 1;
		s->p[at] = 0;
	}
	return s->over ? TBMON_E_BUF : rc;
}

static int rd(const struct tbmon_plat *p, uint64_t addr, uint32_t *v)
{
	if (p->read32_safe)
		return p->read32_safe(p->ctx, addr, v);
	*v = p->ops->read32(p->ops->ctx, addr);
	return 0;
}

static uint32_t le32(const uint8_t *b)
{
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

/* PS words (die 0), named after the PMGR record (always the real record). Port 1 / ATC0 is not listed. */
struct ps_word {
	uint8_t port;
	const char *name;
	uint64_t addr;
};
static const struct ps_word ps_tab[] = {
	/* H1: the CIO, PCIE, CIO_PCIE, CIO_USB and CIO_AUSS groups of ATC1 and the CIO group of ATC2, plus the other groups of both. */
	{2, "ATC1_COMMON", 0x280600210ULL},   {2, "ATC1_CIO", 0x280600290ULL},      {2, "ATC1_PCIE", 0x280600298ULL},
	{2, "ATC1_CIO_PCIE", 0x280600350ULL}, {2, "ATC1_CIO_USB", 0x280600358ULL},  {2, "ATC1_CIO_AUSS", 0x280600360ULL},
	{2, "ATC1_USB_AON", 0x288300160ULL},  {2, "ATC1_PHYMXWRAP", 0x288300170ULL},
	{3, "ATC2_COMMON", 0x280600238ULL},   {3, "ATC2_CIO", 0x2806002e8ULL},      {3, "ATC2_USB_AON", 0x288300178ULL},
	{3, "ATC2_PHYMXWRAP", 0x288300188ULL},
};
#define NPS (sizeof ps_tab / sizeof ps_tab[0])
#define PS_CIO_PORT2 0x280600290ULL /* ATC1_CIO: the H1 `ps_cio` key (INFERRED: one word, expected 0x300 off) */

static void line_fault(struct sb *s, const char *gate, uint64_t addr)
{
	sb_str(s, "TBV ");
	sb_str(s, gate);
	sb_str(s, " FAIL fault=");
	sb_hex(s, addr, 0);
	sb_ch(s, '\n');
}

int tbmon_pmgr(const struct tbmon_plat *p, char *out, size_t cap)
{
	struct sb s = {out, cap, 0, 0};
	uint32_t v, reconfig, ps_cio = 0, hpm_data = 0;
	unsigned i, port;
	int hpm_na = 0;

	for (i = 0; i < NPS; i++) {
		if (rd(p, ps_tab[i].addr, &v)) {
			line_fault(&s, "H1", ps_tab[i].addr);
			return sb_done(&s, TBMON_FAIL);
		}
		if (ps_tab[i].addr == PS_CIO_PORT2)
			ps_cio = v & PS_FLAGS_MASK;
		sb_str(&s, "TBMON ps ");
		sb_str(&s, ps_tab[i].name);
		sb_ch(&s, ' ');
		sb_hex(&s, ps_tab[i].addr, 9);
		sb_ch(&s, '=');
		sb_hex(&s, v, 8);
		sb_ch(&s, '\n');
	}
	if (rd(p, PMGR_RECONFIG_REG, &reconfig)) {
		line_fault(&s, "H1", PMGR_RECONFIG_REG);
		return sb_done(&s, TBMON_FAIL);
	}
	if (!p->hpm)
		hpm_na = 1;
	for (port = HPM_MED_PORT_FIRST; !hpm_na && port <= HPM_MED_PORT_LAST; port++) {
		uint8_t b[5] = {0, 0, 0, 0, 0};

		if (p->hpm->read_reg(p->hpm->ctx, port, 0x5f, b, 5) != TB_OK) {
			sb_str(&s, "TBV H1 FAIL bus=hpm");
			sb_dec(&s, port);
			sb_ch(&s, '\n');
			return sb_done(&s, TBMON_FAIL);
		}
		hpm_data |= le32(b); /* OR of the two ports: nothing attached reads 0 (INFERRED definition of the key) */
	}
	if (p->link_alive && !p->link_alive(p->ctx)) {
		sb_str(&s, "TBV H1 FAIL link=lost\n");
		return sb_done(&s, TBMON_FAIL);
	}
	sb_str(&s, "TBV H1 PASS ps_cio=");
	sb_hex(&s, ps_cio, 3);
	sb_str(&s, " reconfig=");
	sb_hex(&s, reconfig, 8);
	sb_str(&s, " hpm_data=");
	if (hpm_na)
		sb_str(&s, "na");
	else
		sb_hex(&s, hpm_data, 8);
	sb_str(&s, " faults=0 link=");
	sb_str(&s, p->link_alive ? "alive" : "na");
	sb_ch(&s, '\n');
	return sb_done(&s, TBMON_PASS);
}

static void line_refused(struct sb *s, const char *gate)
{
	sb_str(s, "TBV ");
	sb_str(s, gate);
	sb_str(s, " FAIL refused=port1\n");
}

int tbmon_hpm(const struct tbmon_plat *p, unsigned port, char *out, size_t cap)
{
	struct sb s = {out, cap, 0, 0};
	uint8_t st[4] = {0}, da[5] = {0}, id[0x40] = {0}, probe[4];
	uint32_t status, data, n;
	int id_ok, cio;

	if (port == TBSVC_PORT_DEBUG) {
		line_refused(&s, "H2");
		return sb_done(&s, TBMON_E_PORT1);
	}
	if (!hpm_med_port_ok(port) || !p->hpm)
		return sb_done(&s, TBMON_E_ARG);
	if (p->hpm->read_reg(p->hpm->ctx, port, 0x1a, st, 4) != TB_OK) {
		sb_str(&s, "TBV H2 FAIL bus=0x1a\n");
		return sb_done(&s, TBMON_FAIL);
	}
	if (p->hpm->read_reg(p->hpm->ctx, port, 0x5f, da, 5) != TB_OK) {
		sb_str(&s, "TBV H2 FAIL bus=0x5f\n");
		return sb_done(&s, TBMON_FAIL);
	}
	status = le32(st);
	data = le32(da);
	n = hpm_data_status_normalise(data, 0); /* a one-shot read has no previous word: the stateful bits of the normalisation are not used here */
	cio = hpm_cio_present(n) ? 1 : 0;
	if (!cio) {
		sb_str(&s, "TBV H2 FAIL cio=0 data=");
		sb_hex(&s, data, 8);
		sb_ch(&s, '\n');
		return sb_done(&s, TBMON_FAIL);
	}
	/* 0x49 (cable identity, 0x40 bytes). Its first dword is printed raw: the layout is not decoded (UNKNOWN). */
	id_ok = p->hpm->read_reg(p->hpm->ctx, port, 0x49, id, sizeof id) == TB_OK;
	sb_str(&s, "TBV H2 PASS port=");
	sb_dec(&s, port);
	sb_str(&s, " data=");
	sb_hex(&s, data, 8);
	sb_str(&s, " status=");
	sb_hex(&s, status, 8);
	sb_str(&s, " cio=1 gen=");
	sb_dec(&s, (uint32_t)hpm_cio_generation(n));
	sb_str(&s, " spd=");
	sb_dec(&s, (uint32_t)hpm_cio_cable_speed(n));
	sb_str(&s, " plugcnt=");
	if (p->med)
		sb_dec(&s, hpm_med_plug_count(p->med, port));
	else
		sb_str(&s, "na");
	sb_str(&s, " id49=");
	if (id_ok)
		sb_hex(&s, le32(id), 8);
	else
		sb_str(&s, "na");
	/* 0x24 and 0x59 are not read by the reference system (macOS) on the M5 (PROVEN negative): a read is a probe, outside the
	 * mediator's register allow-list, read-only; "absent" = the transport reported an error (existence otherwise UNKNOWN). */
	sb_str(&s, " r24=");
	sb_str(&s, p->hpm->read_reg(p->hpm->ctx, port, 0x24, probe, 4) == TB_OK ? "ok" : "absent");
	sb_str(&s, " r59=");
	sb_str(&s, p->hpm->read_reg(p->hpm->ctx, port, 0x59, probe, 4) == TB_OK ? "ok" : "absent");
	sb_ch(&s, '\n');
	return sb_done(&s, TBMON_PASS);
}

/* Per port: the ACIO CIO PS word, the CIOn reconfig busy bit (bit 2n+1, n = ACIO index) and the __TEXT PA. */
struct fw_port {
	uint64_t ps_addr, text;
	unsigned busy_bit;
};
static const struct fw_port fw_tab[] = {
	{0x280600290ULL, 0x2a9000000ULL, 3}, /* port 2: ATC1_CIO, acio1; __TEXT PROVEN */
	{0x2806002e8ULL, 0x381000000ULL, 5}, /* port 3: ATC2_CIO, acio2; PA from the "same layout" as port 2, INFERRED */
};

int tbmon_fwpeek(const struct tbmon_plat *p, unsigned port, char *out, size_t cap)
{
	struct sb s = {out, cap, 0, 0};
	const struct fw_port *f;
	uint32_t ps, rc, txt0;

	if (port == TBSVC_PORT_DEBUG) {
		line_refused(&s, "H4a");
		return sb_done(&s, TBMON_E_PORT1);
	}
	if (port < 2 || port > 3)
		return sb_done(&s, TBMON_E_ARG);
	f = &fw_tab[port - 2];
	if (rd(p, f->ps_addr, &ps)) {
		line_fault(&s, "H4a", f->ps_addr);
		return sb_done(&s, TBMON_FAIL);
	}
	if (rd(p, PMGR_RECONFIG_REG, &rc)) {
		line_fault(&s, "H4a", PMGR_RECONFIG_REG);
		return sb_done(&s, TBMON_FAIL);
	}
	ps &= PS_FLAGS_MASK;
	if ((ps & PS_ON_MASK) != PS_ON_MASK) { /* never read an unpowered ACIO window */
		sb_str(&s, "TBV H4a FAIL stage=ps ps=");
		sb_hex(&s, ps, 3);
		sb_ch(&s, '\n');
		return sb_done(&s, TBMON_FAIL);
	}
	if (rd(p, f->text, &txt0)) {
		line_fault(&s, "H4a", f->text);
		return sb_done(&s, TBMON_FAIL);
	}
	sb_str(&s, "TBV H4a PASS ps=");
	sb_hex(&s, ps, 3);
	sb_str(&s, " reconfig=");
	sb_str(&s, (rc >> f->busy_bit) & 1u ? "busy" : "idle");
	sb_str(&s, " fw_present="); /* INFERRED: non-zero and not all-ones; the content is not validated */
	sb_ch(&s, txt0 != 0 && txt0 != 0xffffffffu ? '1' : '0');
	sb_str(&s, " txt0=");
	sb_hex(&s, txt0, 8);
	sb_ch(&s, '\n');
	return sb_done(&s, TBMON_PASS);
}


/* `tb hpm <port> <reg> [len]`: one raw read of an allow-listed register. The select-register write that is part of the HPM read protocol
 * happens inside p->hpm->read_reg (macOS does the same); no HPM register write is reachable from here. */
struct hpm_reg {
	uint8_t reg, len; /* len = the default length */
};
static const struct hpm_reg hpm_allow[] = {
	{0x03, 4}, {0x14, 11}, {0x1a, 5}, {0x24, 4}, {0x28, 4}, {0x48, 4}, {0x49, 64}, {0x58, 9}, {0x59, 4}, {0x5e, 4}, {0x5f, 5},
};
#define HPM_RAW_MAXLEN 64u

static void line_hpm_err(struct sb *s, unsigned port, uint32_t reg, uint32_t len, const char *why)
{
	sb_str(s, "tb hpm: port=");
	sb_dec(s, port);
	sb_str(s, " reg=");
	sb_hex(s, reg, 2);
	sb_str(s, " len=");
	sb_dec(s, len);
	sb_str(s, " error=");
	sb_str(s, why);
	sb_ch(s, '\n');
}

int tbmon_hpm_raw(const struct tbmon_plat *p, unsigned port, uint32_t reg, uint32_t len, char *out, size_t cap)
{
	struct sb s = {out, cap, 0, 0};
	uint8_t buf[HPM_RAW_MAXLEN];
	unsigned i;
	int known = 0;

	if (port == TBSVC_PORT_DEBUG) { /* before anything else: the debug link's own controller is never touched */
		sb_str(&s, "tb hpm: refused port=1 (the debug link; only port 2 or 3)\n");
		return sb_done(&s, TBMON_E_PORT1);
	}
	if (!hpm_med_port_ok(port)) {
		line_hpm_err(&s, port, reg, len, "port-not-2-or-3");
		return sb_done(&s, TBMON_E_ARG);
	}
	for (i = 0; i < sizeof hpm_allow / sizeof hpm_allow[0]; i++)
		if (hpm_allow[i].reg == reg) {
			known = 1;
			if (len == 0)
				len = hpm_allow[i].len;
		}
	if (!known) {
		line_hpm_err(&s, port, reg, len, "reg-not-allowed");
		return sb_done(&s, TBMON_E_ARG);
	}
	if (len > HPM_RAW_MAXLEN) {
		line_hpm_err(&s, port, reg, len, "len-over-64");
		return sb_done(&s, TBMON_E_ARG);
	}
	if (!p->hpm || p->hpm->read_reg(p->hpm->ctx, port, (uint8_t)reg, buf, len) != TB_OK) {
		line_hpm_err(&s, port, reg, len, p->hpm ? "bus" : "no-bus");
		return sb_done(&s, TBMON_FAIL);
	}
	sb_str(&s, "tb hpm: port=");
	sb_dec(&s, port);
	sb_str(&s, " reg=");
	sb_hex(&s, reg, 2);
	sb_str(&s, " len=");
	sb_dec(&s, len);
	sb_str(&s, " data=");
	for (i = 0; i < len; i++) {
		sb_ch(&s, "0123456789abcdef"[buf[i] >> 4]);
		sb_ch(&s, "0123456789abcdef"[buf[i] & 15]);
	}
	sb_ch(&s, '\n');
	return sb_done(&s, TBMON_PASS);
}

/* `tb ps`: the PS words of the ATC1 / ATC2 domains and the CIO reconfig register (the H1a list), read only. */
int tbmon_ps(const struct tbmon_plat *p, char *out, size_t cap)
{
	struct sb s = {out, cap, 0, 0};
	uint32_t v;
	unsigned i;

	for (i = 0; i < NPS; i++) {
		if (rd(p, ps_tab[i].addr, &v)) {
			sb_str(&s, "tb ps: FAIL fault=");
			sb_hex(&s, ps_tab[i].addr, 0);
			sb_ch(&s, '\n');
			return sb_done(&s, TBMON_FAIL);
		}
		sb_str(&s, "tb ps: ");
		sb_str(&s, ps_tab[i].name);
		sb_ch(&s, ' ');
		sb_hex(&s, ps_tab[i].addr, 9);
		sb_ch(&s, '=');
		sb_hex(&s, v, 8);
		sb_ch(&s, '\n');
	}
	if (rd(p, PMGR_RECONFIG_REG, &v)) {
		sb_str(&s, "tb ps: FAIL fault=");
		sb_hex(&s, PMGR_RECONFIG_REG, 0);
		sb_ch(&s, '\n');
		return sb_done(&s, TBMON_FAIL);
	}
	sb_str(&s, "tb ps: CIO_RECONFIG ");
	sb_hex(&s, PMGR_RECONFIG_REG, 9);
	sb_ch(&s, '=');
	sb_hex(&s, v, 8);
	sb_ch(&s, '\n');
	return sb_done(&s, TBMON_PASS);
}

/* COMMON_DP_0..3 PS words of an ATC: 0x2883000b8 for ATC1 (port 2), 0x2883000d8 for ATC2 (port 3), 8 bytes apart (PMGR records 0xf2..0xf5 / 0xf6..; PROVEN from the ADT list).
 * ATC0 (port 1) is not listed. */
static uint64_t ps_dp_base(unsigned port)
{
	return port == 2 ? 0x2883000b8ULL : 0x2883000d8ULL;
}

static int dpalt_one(const struct tbmon_plat *p, unsigned port, struct sb *s)
{
	uint8_t st[4] = {0}, da[5] = {0}, sid[9] = {0};
	uint32_t status, data, n, ps[4], r0 = 0, r4 = 0, lane = 0, proto = 0;
	unsigned i;
	int sid_ok, row2 = 0;
	const char *phy = "na";

	if (p->hpm->read_reg(p->hpm->ctx, port, 0x1a, st, 4) != TB_OK || p->hpm->read_reg(p->hpm->ctx, port, 0x5f, da, 5) != TB_OK) {
		sb_str(s, "TBV DPALT FAIL port=");
		sb_dec(s, port);
		sb_str(s, " bus=hpm\n");
		return TBMON_FAIL;
	}
	status = le32(st);
	data = le32(da);
	n = hpm_data_status_normalise(data, 0);
	sid_ok = p->hpm->read_reg(p->hpm->ctx, port, 0x58, sid, sizeof sid) == TB_OK;
	for (i = 0; i < 4; i++)
		if (rd(p, ps_dp_base(port) + 8u * i, &ps[i])) {
			line_fault(s, "DPALT", ps_dp_base(port) + 8u * i);
			return TBMON_FAIL;
		}
	if (p->phy_rd && !p->phy_rd(p->ctx, port, 39, 0, &r0) && !p->phy_rd(p->ctx, port, 39, 4, &r4)) {
		/* the R39 rule of tb_phy_cio_seq.h: 0x04 = off, low bits 0x1b with R39+4 bits 0,1 = up (CIO-mode bring-up ran), anything else partial */
		if ((r0 & 0x1f) == 0x04)
			phy = "off";
		else if ((r0 & 0x1f) == 0x1b && (r4 & 3) == 3)
			phy = "up";
		else
			phy = "partial";
		if (phy[0] == 'u' && !p->phy_rd(p->ctx, port, 2, 0x6c, &lane) && !p->phy_rd(p->ctx, port, 2, 0x78, &proto))
			row2 = 1;
	}
	sb_str(s, "TBV DPALT PASS port=");
	sb_dec(s, port);
	sb_str(s, " status=");
	sb_hex(s, status, 8);
	sb_str(s, " data=");
	sb_hex(s, data, 8);
	sb_str(s, " dp=");
	sb_dec(s, (n & HPM_N_DP) ? 1 : 0);
	sb_str(s, " sink=");
	sb_dec(s, (n & HPM_N_DP_SINK) ? 1 : 0);
	sb_str(s, " pin=");
	sb_dec(s, (n >> HPM_N_DP_PIN_SHIFT) & 3u);
	sb_str(s, " hpd=");
	sb_dec(s, (n & HPM_N_HPD_LEVEL) ? 1 : 0);
	sb_str(s, " irq=");
	sb_dec(s, (data & HPM_R_HPD_IRQ) ? 1 : 0);
	sb_str(s, " cio=");
	sb_dec(s, hpm_cio_present(n) ? 1 : 0);
	sb_str(s, " usb3=");
	sb_dec(s, (n & HPM_N_USB3) ? 1 : 0);
	sb_str(s, " flip=");
	sb_dec(s, (n & HPM_N_FLIPPED) ? 1 : 0);
	sb_str(s, " dpsid=");
	if (sid_ok)
		for (i = 0; i < sizeof sid; i++) {
			sb_ch(s, "0123456789abcdef"[sid[i] >> 4]);
			sb_ch(s, "0123456789abcdef"[sid[i] & 15]);
		}
	else
		sb_str(s, "na");
	sb_str(s, " ps_dp=");
	for (i = 0; i < 4; i++) {
		if (i)
			sb_ch(s, ',');
		sb_hex(s, ps[i] & PS_FLAGS_MASK, 3);
	}
	sb_str(s, " phy=");
	sb_str(s, phy);
	sb_str(s, " lane=");
	if (row2)
		sb_hex(s, lane, 8);
	else
		sb_str(s, "na");
	sb_str(s, " proto=");
	if (row2)
		sb_hex(s, proto, 8);
	else
		sb_str(s, "na");
	sb_ch(s, '\n');
	return TBMON_PASS;
}

int tbmon_dpalt(const struct tbmon_plat *p, unsigned port, char *out, size_t cap)
{
	struct sb s = {out, cap, 0, 0};
	unsigned pt;
	int rc = TBMON_PASS;

	if (port == TBSVC_PORT_DEBUG) {
		line_refused(&s, "DPALT");
		return sb_done(&s, TBMON_E_PORT1);
	}
	if (!p->hpm || (port && !hpm_med_port_ok(port)))
		return sb_done(&s, TBMON_E_ARG);
	for (pt = HPM_MED_PORT_FIRST; pt <= HPM_MED_PORT_LAST; pt++)
		if ((!port || port == pt) && dpalt_one(p, pt, &s))
			rc = TBMON_FAIL;
	return sb_done(&s, rc);
}

static int is_sp(char c)
{
	return c == ' ' || c == '\t';
}

/* Number at *c: decimal or 0x hex; advances *c; 0 when there is none. */
static int num_at(const char **c, uint32_t *v)
{
	const char *q = *c;
	uint32_t r = 0;
	unsigned nd = 0, base = 10;

	if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
		base = 16;
		q += 2;
	}
	for (;; q++, nd++) {
		unsigned d;

		if (*q >= '0' && *q <= '9')
			d = (unsigned)(*q - '0');
		else if (base == 16 && *q >= 'a' && *q <= 'f')
			d = (unsigned)(*q - 'a') + 10;
		else if (base == 16 && *q >= 'A' && *q <= 'F')
			d = (unsigned)(*q - 'A') + 10;
		else
			break;
		if (r > 0xfffffffu)
			return 0;
		r = r * base + d;
	}
	if (!nd)
		return 0;
	*v = r;
	*c = q;
	return 1;
}

int tbmon_run(const struct tbmon_plat *p, const char *cmd, char *out, size_t cap)
{
	const char *c = cmd;
	unsigned port = 0, nd = 0;
	int which;

	if (cap)
		out[0] = 0;
	if (!p || !p->ops || !cmd)
		return TBMON_E_ARG;
	while (is_sp(*c))
		c++;
	if (c[0] == 'p' && c[1] == 'm' && c[2] == 'g' && c[3] == 'r' && c[4] == 0)
		return tbmon_pmgr(p, out, cap);
	if (c[0] == 'p' && c[1] == 's' && c[2] == 0)
		return tbmon_ps(p, out, cap);
	if (c[0] == 'd' && c[1] == 'p' && c[2] == 'a' && c[3] == 'l' && c[4] == 't' && (c[5] == 0 || is_sp(c[5]))) { /* `dpalt [<port>]` */
		const char *q = c + 5;
		uint32_t pt = 0;

		while (is_sp(*q))
			q++;
		if (*q && (!num_at(&q, &pt) || pt > 99))
			return TBMON_E_ARG;
		while (is_sp(*q))
			q++;
		if (*q)
			return TBMON_E_ARG;
		return tbmon_dpalt(p, pt, out, cap);
	}
	if (c[0] == 'h' && c[1] == 'p' && c[2] == 'm' && is_sp(c[3])) { /* `hpm <port> <reg> [len]`: the raw read (a lone port is the H2 line below) */
		const char *q = c + 3;
		uint32_t pt, rg, ln = 0;

		while (is_sp(*q))
			q++;
		if (num_at(&q, &pt)) {
			while (is_sp(*q))
				q++;
			if (*q) {
				if (q[0] != '0' || (q[1] != 'x' && q[1] != 'X') || !num_at(&q, &rg)) /* the register is always written 0x.. */
					return TBMON_E_ARG;
				while (is_sp(*q))
					q++;
				if (*q && (!num_at(&q, &ln) || ln == 0))
					return TBMON_E_ARG;
				while (is_sp(*q))
					q++;
				if (*q || rg > 0xff)
					return TBMON_E_ARG;
				return tbmon_hpm_raw(p, pt, rg, ln, out, cap);
			}
		}
	}
	if (c[0] == 'h' && c[1] == 'p' && c[2] == 'm' && is_sp(c[3])) {
		which = 1;
		c += 3;
	} else if (c[0] == 'f' && c[1] == 'w' && c[2] == 'p' && c[3] == 'e' && c[4] == 'e' && c[5] == 'k' && is_sp(c[6])) {
		which = 2;
		c += 6;
	} else
		return TBMON_E_ARG;
	while (is_sp(*c))
		c++;
	for (; *c >= '0' && *c <= '9'; c++, nd++)
		port = port * 10 + (unsigned)(*c - '0');
	while (is_sp(*c))
		c++;
	if (nd == 0 || nd > 2 || *c)
		return TBMON_E_ARG;
	return which == 1 ? tbmon_hpm(p, port, out, cap) : tbmon_fwpeek(p, port, out, cap);
}
