/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "obtb_seq.h"

/* The per-port constants of the driver, one table (ADT: apciec0/1/2 = ports 1/2/3, MSI-GENERIC correction). Port 1 is the debug link: present in the table,
 * disabled by policy (TEMPORARY, until the link has another carrier), so no code path that runs today touches it. `pcie`: the EL2 PCIe services (TB_RC, TB_DART,
 * the page-0 trap) exist for that root: one instance per root since EVENTS-PORTS C, apciec1 (port 2) and apciec2 (port 3). The step still asks EL2 (TB_RC and
 * TB_DART QUERY for the port) and skips the PCIe tunnel when the root is not served. */
static const struct obtb_port_info ports[] = {
	{ 1, 0, 0, 0 },
	{ 2, 1, 1, 1 },
	{ 3, 1, 2, 1 },
};

const struct obtb_port_info *obtb_port_lookup(unsigned port)
{
	unsigned i;

	for (i = 0; i < sizeof ports / sizeof ports[0]; i++)
		if (ports[i].port == port)
			return &ports[i];
	return 0;
}

int obtb_port_ok_mask(unsigned port, unsigned mask)
{
	const struct obtb_port_info *p = obtb_port_lookup(port);

	return p && p->enabled && ((mask >> port) & 1u);
}

int obtb_port_ok(unsigned port) { return obtb_port_ok_mask(port, OBTB_PORTS); }

void obtb_seq_init(struct obtb_seq *s)
{
	s->step = OBTB_STEP_PHY;
	s->done = 0;
	s->fail_step = -1;
	s->fail_code = 0;
}

int obtb_seq_next(const struct obtb_seq *s) { return s->step; }

int obtb_seq_result(struct obtb_seq *s, int rc)
{
	if (s->step >= OBTB_STEP_UP)
		return s->step;
	if (rc) {
		s->fail_step = s->step;
		s->fail_code = rc;
		s->step = OBTB_STEP_FAILED;
		return s->step;
	}
	s->done |= 1u << s->step;
	s->step++;
	return s->step;
}

unsigned obtb_seq_teardown(const struct obtb_seq *s, int *steps, unsigned cap)
{
	static const int undo[4] = {OBTB_STEP_RING0, OBTB_STEP_DART, OBTB_STEP_DOMAINS, OBTB_STEP_PHY};
	unsigned i, n = 0;

	for (i = 0; i < 4; i++) {
		/* a ring, DART or domains step that failed half way may have left state: undo it too (a failed PHY step is obatc's own) */
		int touched = (s->done >> undo[i]) & 1u || (s->fail_step == undo[i] && undo[i] != OBTB_STEP_PHY);

		if (touched && n < cap)
			steps[n++] = undo[i];
	}
	return n;
}

const char *obtb_seq_name(int step)
{
	static const char *const n[OBTB_NSTEPS] = {"phy", "domains", "phyup", "edge", "rtkit", "m3ctrl", "fwready", "tunables", "dart", "ring0", "read", "lstx", "enum", "up", "failed"};

	return step >= 0 && step < OBTB_NSTEPS ? n[step] : "?";
}

int obtb_fw_ready(uint32_t v) { return (v & OBTB_FWSTATE_MASK) == OBTB_FWSTATE_READY; }

/* macOS applyTunables order at the end of the embedded-CPU start; rows and bases as the monitor applies them (tbmon h5_tunables). */
const struct obtb_tun_src obtb_tun_order[OBTB_NTUN] = {
	{"top_tunables", 1, 0},
	{"hbw_fabric_tunables", 2, 0},
	{"lbw_fabric_tunables", 3, 0},
	{"hi_up_tx_desc_fabric_tunables", 0, 0xe8000},
	{"hi_up_tx_data_fabric_tunables", 0, 0xec000},
	{"hi_up_rx_desc_fabric_tunables", 0, 0xf0000},
	{"hi_up_wr_fabric_tunables", 0, 0xf4000},
	{"hi_up_merge_fabric_tunables", 0, 0xf8000},
	{"hi_dn_merge_fabric_tunables", 0, 0xfc000},
	{"fw_int_ctl_management_tunables", 0, 0x4000},
};

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32; }

unsigned obtb_tun_count(uint32_t len) { return len % 24u ? 0 : len / 24u; }

int obtb_tun_get(const uint8_t *buf, uint32_t len, unsigned i, struct obtb_tun *t)
{
	const uint8_t *r;

	if (i >= obtb_tun_count(len))
		return -1;
	r = buf + 24u * i;
	t->off = le32(r);
	t->size = le32(r + 4);
	t->mask = le64(r + 8);
	t->val = le64(r + 16);
	return 0;
}

int obtb_tun_check(const uint8_t *buf, uint32_t len, uint32_t base, uint32_t row_len)
{
	unsigned i, n = obtb_tun_count(len);
	struct obtb_tun t;

	if (!n)
		return -1;
	for (i = 0; i < n; i++) {
		obtb_tun_get(buf, len, i, &t);
		if (t.size != 4 || row_len < 4u || base > row_len - 4u || t.off > row_len - 4u - base)
			return -(int)(1 + i);
	}
	return 0;
}

uint32_t obtb_tun_word(uint32_t old, uint64_t mask, uint64_t val) { return (old & ~(uint32_t)mask) | (uint32_t)val; }
