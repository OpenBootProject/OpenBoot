/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbmon_glue.c: main-core glue of the `tb` monitor command (TB_MON=1 builds only); see tbmon_glue.h for the choice of core.
 *
 * Read side: guarded 32-bit reads, and the HPM register transport of ports 2 and 3 (hpm1 / hpm2 of the ADT, over OpenBoot's SPMI driver). hpm_chip_open sends one
 * SPMI wake-up to the chip (a bus write on the first `tb hpm` of a port, not persistent); every register read writes the select register (0x80 | reg) into the chip,
 * which is the protocol of a read. These two are the only bus writes. No HPM write call is linked
 * into this file: write_reg only returns an error.
 */
#include "../dbg/dbg_config.h" /* TB_MON_WRITE comes from build/dbg_cfg.h */
#include "tbmon_glue.h"
#include "tbmon_glue_int.h"
#include "../exception.h"
#include "../hpm_debug.h"
#include "../utils.h"
#include "../tbcore/hpm_mediator.h"
#ifdef TB_USB_MON
#include "tbusb.h"
#endif
#include "../adt.h"

/* One guarded load: the faulting access is skipped silently and counted in exc_count (exception.c). An asynchronous SError is not caught here. */
int tbmon_glue_rd32(uint64_t addr, uint32_t *v)
{
	enum exc_guard_t saved = exc_guard;
	int before = exc_count;
	u32 x;

	exc_guard = GUARD_SKIP | GUARD_SILENT;
	x = read32(addr);
	sysop("dsb sy");
	sysop("isb");
	exc_guard = saved;
	if (exc_count != before)
		return -1;
	*v = x;
	return 0;
}

int tbmon_glue_wr32(uint64_t addr, uint32_t v)
{
	enum exc_guard_t saved = exc_guard;
	int before = exc_count;

	exc_guard = GUARD_SKIP | GUARD_SILENT;
	write32(addr, v);
	sysop("dsb sy");
	sysop("isb");
	exc_guard = saved;
	return exc_count != before ? -1 : 0;
}

static uint32_t ops_read32(void *ctx, uint64_t addr)
{
	uint32_t v;

	(void)ctx;
	return tbmon_glue_rd32(addr, &v) ? 0xffffffffu : v;
}

static int plat_read32_safe(void *ctx, uint64_t addr, uint32_t *v)
{
	(void)ctx;
	return tbmon_glue_rd32(addr, v);
}

/* hpm1 = port 2, hpm2 = port 3 (docs-src/m5/hardware.md); opened once, on first use. */
static struct hpm_chip g_chip[2];
static int g_chip_rc[2] = {1, 1}; /* 1 = not opened yet */

static int bus_read_reg(void *ctx, unsigned port, uint8_t reg, uint8_t *buf, unsigned len)
{
	static const char *const name[2] = {"hpm1", "hpm2"};
	unsigned i = port - 2, off;

	(void)ctx;
	if (port < 2 || port > 3 || !len)
		return TB_ERR_INVAL;
	if (g_chip_rc[i] != 0)
		g_chip_rc[i] = hpm_chip_open(name[i], &g_chip[i]);
	if (g_chip_rc[i])
		return TB_ERR_INVAL;
	if (len <= 16)
		return hpm_reg_read(&g_chip[i], reg, buf, len) ? TB_ERR_INVAL : TB_OK;
	for (off = 0; off < len; off += 16) { /* one SPMI read carries 16 bytes: a long register is read in pieces */
		unsigned n = len - off < 16 ? len - off : 16;

		if (hpm_reg_read_at(&g_chip[i], reg, (u8)off, buf + off, n))
			return TB_ERR_INVAL;
	}
	return TB_OK;
}

static int bus_write_reg(void *ctx, unsigned port, uint8_t reg, const uint8_t *buf, unsigned len)
{
	(void)ctx;
	(void)port;
	(void)reg;
	(void)buf;
	(void)len;
	return TB_ERR_INVAL; /* no HPM write path exists in this command */
}

/* ATC PHY register row of atc-phy<port-1> from the ADT `reg` list (row numbering of tb_phy_cio_seq.h). Row 2 is read only when the caller saw R39 say "up". */
static int plat_phy_rd(void *ctx, unsigned port, unsigned row, uint32_t off, uint32_t *v)
{
	char path[32];
	int trace[8];
	u64 a, sz;

	(void)ctx;
	if (port < 2 || port > 3 || (row != 2 && row != 39))
		return -1;
	snprintf(path, sizeof path, "/arm-io/atc-phy%u", port - 1);
	if (adt_path_offset_trace(adt, path, trace) < 0 || adt_get_reg(adt, trace, "reg", (int)row, &a, &sz) < 0 || off + 4 > sz)
		return -1;
	return tbmon_glue_rd32(a + off, v);
}

static const struct hpm_med_bus g_bus = {NULL, bus_read_reg, bus_write_reg};
static const struct tb_ops g_ops = {.read32 = ops_read32};
static const struct tbmon_plat g_plat = {.ops = &g_ops, .read32_safe = plat_read32_safe, .hpm = &g_bus, .phy_rd = plat_phy_rd};

const struct tbmon_plat *tbmon_glue_plat(void)
{
	return &g_plat;
}

static int is_sp(char c)
{
	return c == ' ' || c == '\t';
}

#ifdef TB_DP_VIDEO
void tbmon_glue_idle(void)
{
	tbmon_dp_idle();
}
#endif

int tbmon_glue_run(const char *text, char *out, size_t cap)
{
	const char *c = text;
	int rc;

	while (is_sp(*c))
		c++;
#ifdef TB_USB_MON
	if (c[0] == 'u' && c[1] == 's' && c[2] == 'b' && is_sp(c[3])) { /* `usb <port>`: tbusb.c */
		unsigned pt = 0, nd = 0;

		for (c += 3; is_sp(*c); c++)
			;
		for (; *c >= '0' && *c <= '9' && nd < 2; c++, nd++)
			pt = pt * 10 + (unsigned)(*c - '0');
		if (nd && !*c && tbusb_run(pt, out, cap) == 0)
			return 0;
		snprintf(out, cap, "tb usb: usage: tb usb <port 2|3>\n");
		return -22;
	}
#endif
#ifdef TB_DP_VIDEO
	if (tbmon_dp_is_cmd(c)) /* `tb dpx` / `tb tmu`: soc/<soc>/tbmon_dp.c */
		return tbmon_dp_run(c, out, cap);
#endif
#ifdef TB_MON_WRITE
	if (tbmon_w_is_cmd(c))
		return tbmon_w_run(c, out, cap);
#endif
	rc = tbmon_run(&g_plat, c, out, cap);
	if (rc == TBMON_E_ARG) {
		snprintf(out, cap, "tb: usage: tb hpm <port 2|3> <reg> [len] | tb ps | tb dpalt [port 2|3]%s\n",
#ifdef TB_MON_WRITE
			 " | tb h3|h3k|h4a|rcfg|h4b|h5|off <port 2|3>"
#else
			 ""
#endif
		);
		return -22;
	}
	return 0; /* a PASS, a FAIL line, port 1 refused or a short buffer: the text says which */
}
