/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbusb.c: `tb usb <port 2|3>` (TB_USB_MON=1 builds only): read-only state of the direct-USB path of one Type-C port.
 *
 * Output, one line each (nothing is written; the only bus writes are the HPM select-register writes of a register read):
 *   tb usb: hpm     the port controller: 0x03 mode word, 0x1a status, 0x5f data status decoded, 0x48, 0x5e, 0x14 raw
 *   tb usb: ps      the PMGR PS words of the clock gates of atc-phyN, usb-drdN and dart-usbN (N = port - 1)
 *   tb usb: phy     atc-phy USB2 block (USBCTL, CTL, SIG, MISCTUNE) and the pipe handler words
 *   tb usb: xhci    dwc3 GSNPSID / GCTL / GSTS and the xHCI USBCMD / USBSTS / PORTSC of root ports 1 and 2
 * phy and xhci are read only when every PS word of the port's atc-phy and usb-drd gates reads ON (low byte 0xff): never an unpowered block.
 * Port 1 (the debug link, drd0) is refused before anything is read.
 */
#include "tbusb.h"
#include "tbmon_glue.h"
#include "tbmon_glue_int.h"
#include "../adt.h"
#include "../pmgr.h"
#include "../usb.h"
#include "../utils.h"
#include "../vsprintf.h"
#include <stdarg.h>
#include "../tbcore/hpm_decode.h"
#include "../tbcore/hpm_mediator.h"

struct o {
	char *p;
	size_t cap, len;
};

static void add(struct o *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void add(struct o *o, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (o->len + 1 >= o->cap)
		return;
	va_start(ap, fmt);
	n = vsnprintf(o->p + o->len, o->cap - o->len, fmt, ap);
	va_end(ap);
	if (n > 0)
		o->len += (size_t)n < o->cap - o->len ? (size_t)n : o->cap - o->len - 1;
}

static void hpm_reg(struct o *o, const struct hpm_med_bus *b, unsigned port, uint8_t reg, unsigned len, uint32_t *w0)
{
	uint8_t d[16] = {0};
	unsigned i;

	if (b->read_reg(b->ctx, port, reg, d, len) != TB_OK) {
		add(o, " r%02x=bus-err", reg);
		return;
	}
	add(o, " r%02x=", reg);
	for (i = len; i-- > 0;)
		add(o, "%02x", d[i]); /* most significant byte first, as a number */
	if (w0)
		*w0 = (uint32_t)d[0] | (uint32_t)d[1] << 8 | (uint32_t)d[2] << 16 | (uint32_t)d[3] << 24;
}

static void data_flags(struct o *o, uint32_t raw)
{
	uint32_t n = hpm_data_status_normalise(raw, 0);

	add(o, " flags:");
	add(o, "%s", n & HPM_N_CONNECTED ? " conn" : " noconn");
	add(o, "%s", n & HPM_N_FLIPPED ? " flip" : "");
	add(o, "%s", n & HPM_N_USB2 ? " usb2" : "");
	add(o, "%s", n & HPM_N_USB3 ? " usb3" : "");
	add(o, "%s", n & HPM_N_UFP ? " ufp" : " dfp?"); /* R7 clear = M5 is not the device; INFERRED as host */
	add(o, "%s", n & HPM_N_DP ? " dp" : "");
	add(o, "%s", n & HPM_N_CIO ? " cio" : "");
	add(o, "%s", n & HPM_N_USB4 ? " usb4" : "");
}

/* PS words of the clock gates of one ADT node; *all_on is cleared when a word is not ON. */
static void node_ps(struct o *o, const char *path, int *all_on)
{
	int node = adt_path_offset(adt, path);
	u32 len = 0, i;
	const u8 *g;

	if (node < 0 || !(g = adt_getprop(adt, node, "clock-gates", &len)) || !len) {
		add(o, " %s=no-gates", path + 8);
		*all_on = 0;
		return;
	}
	for (i = 0; i + 4 <= len; i += 4) {
		u32 ent = g[i] | g[i + 1] << 8 | g[i + 2] << 16 | (u32)g[i + 3] << 24, v;
		struct pmgr_desc d;

		if (pmgr_dev_describe((u16)(ent & 0xffff), &d) || !d.ps_addr) {
			add(o, " 0x%x=virtual", ent & 0xffff);
			continue;
		}
		if (tbmon_glue_rd32(d.ps_addr + (ent >> 28) * PMGR_DIE_OFFSET, &v)) {
			add(o, " %s=fault", d.name);
			*all_on = 0;
			continue;
		}
		add(o, " %s=0x%03x", d.name, v & 0x3ff);
		if ((v & 0xff) != 0xff)
			*all_on = 0;
	}
}

#define RDW(var, addr, o, tag)                                                                                             \
	do {                                                                                                               \
		if (tbmon_glue_rd32((addr), &(var))) {                                                                     \
			add((o), " <fault %s 0x%lx>", (tag), (unsigned long)(addr));                                      \
			(var) = 0xdeadfa17u;                                                                               \
		}                                                                                                          \
	} while (0)

int tbusb_run(unsigned port, char *out, size_t cap)
{
	struct o o = {out, cap, 0};
	const struct hpm_med_bus *b = tbmon_glue_plat()->hpm;
	struct usb_drd_regs r;
	char path[32];
	int all_on = 1;
	uint32_t data = 0, v[8], opoff;
	u64 base, op;
	unsigned drd = port - 1;

	if (cap)
		out[0] = 0;
	if (port == 1) {
		add(&o, "tb usb: refused port=1 (the debug link; only port 2 or 3)\n");
		return 0;
	}
	if (port != 2 && port != 3)
		return -22;
	add(&o, "tb usb: port=%u drd=%u\n", port, drd);
	add(&o, "tb usb: hpm");
	hpm_reg(&o, b, port, 0x03, 4, NULL);
	hpm_reg(&o, b, port, 0x1a, 4, NULL);
	hpm_reg(&o, b, port, 0x5f, 5, &data);
	hpm_reg(&o, b, port, 0x48, 4, NULL);
	hpm_reg(&o, b, port, 0x5e, 4, NULL);
	hpm_reg(&o, b, port, 0x14, 11, NULL);
	data_flags(&o, data);
	add(&o, "\ntb usb: ps");
	snprintf(path, sizeof path, FMT_ATC_PATH, drd);
	node_ps(&o, path, &all_on);
	snprintf(path, sizeof path, FMT_DRD_PATH, drd);
	node_ps(&o, path, &all_on);
	snprintf(path, sizeof path, "/arm-io/dart-usb%u", drd);
	{
		int dart_on = 1;

		node_ps(&o, path, &dart_on);
	}
	add(&o, " all_on=%d\n", all_on);
	if (!all_on) {
		add(&o, "tb usb: phy/xhci not read (a PS word is not ON)\n");
		return 0;
	}
	if (usb_drd_get_regs(drd, &r) < 0) {
		add(&o, "tb usb: no ADT regs for drd%u\n", drd);
		return 0;
	}
	add(&o, "tb usb: phy @0x%lx", (unsigned long)r.atc);
	RDW(v[0], r.atc + 0x00, &o, "phy");
	RDW(v[1], r.atc + 0x04, &o, "phy");
	RDW(v[2], r.atc + 0x08, &o, "phy");
	RDW(v[3], r.atc + 0x1c, &o, "phy");
	add(&o, " usbctl=0x%x ctl=0x%x sig=0x%x misctune=0x%x", v[0], v[1], v[2], v[3]);
	RDW(v[0], r.drd_regs_unk3 + 0x0c, &o, "pipe");
	RDW(v[1], r.drd_regs_unk3 + 0x10, &o, "pipe");
	RDW(v[2], r.drd_regs_unk3 + 0x14, &o, "pipe");
	add(&o, " pipe@0x%lx mux=0x%x lockreq=0x%x lockack=0x%x\n", (unsigned long)r.drd_regs_unk3, v[0], v[1], v[2]);
	base = r.drd_regs;
	RDW(v[0], base + 0xc120, &o, "dwc3");
	RDW(v[1], base + 0xc110, &o, "dwc3");
	RDW(v[2], base + 0xc118, &o, "dwc3");
	RDW(opoff, base, &o, "xhci");
	op = base + (opoff & 0xff);
	RDW(v[3], op, &o, "xhci");
	RDW(v[4], op + 4, &o, "xhci");
	RDW(v[5], op + 0x400, &o, "xhci");
	RDW(v[6], op + 0x410, &o, "xhci");
	add(&o, "tb usb: xhci @0x%lx gsnpsid=0x%x gctl=0x%x gsts=0x%x usbcmd=0x%x usbsts=0x%x portsc1(usb2)=0x%x portsc2(usb3)=0x%x\n",
	    (unsigned long)base, v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
	return 0;
}
