/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* usb_ss_pipe.c: see usb_ss_pipe.h. */
#include <string.h>
#include "usb_ss_pipe.h"

/* ACIOPHY_BIST_BLK (atc-phyN row 35) */
#define BIST_CFG1 0x04u   /* bit0 enable, bit3 load pulse */
#define BIST_CFG2 0x08u   /* bit5 pulse */
#define BIST_STAT 0x104u  /* MAC_STATUS2: bit6 done, bit8 busy */
#define BIST_OV1 0x10cu
#define BIST_OV2 0x110u

/* ceilings in microseconds (the reference values) */
#define T_LOCK 6000u    /* lock ack, set and clear */
#define T_NS 1000u      /* NON_SELECTED NPD / NATIVE_RESET */
#define T_READY 100000u /* PIPE_PHY_READY */
#define T_BIST1 20000u
#define T_BIST2 130000u
#define T_BIST3 1000u

static uint32_t rd(const struct usb_ss_pipe *p, uint64_t a) { return p->ops->read32(p->ops->ctx, a); }
static void wr(const struct usb_ss_pipe *p, uint64_t a, uint32_t v) { p->ops->write32(p->ops->ctx, a, v); }
static void rmw(const struct usb_ss_pipe *p, uint64_t a, uint32_t clr, uint32_t set) { wr(p, a, (rd(p, a) & ~clr) | set); }
static int poll(const struct usb_ss_pipe *p, uint64_t a, uint32_t m, uint32_t w, uint32_t us) { return p->ops->poll32(p->ops->ctx, a, m, w, us); }
static void dly(const struct usb_ss_pipe *p, uint32_t us) { p->ops->delay_us(p->ops->ctx, us); }

static void pulse(const struct usb_ss_pipe *p, uint32_t off, uint32_t bit)
{
	rmw(p, p->bist + off, 0, bit);
	rmw(p, p->bist + off, bit, 0);
}

/* the PIPE BIST override on: the PHY drives the PIPE status while the mux moves */
static void bist_on(const struct usb_ss_pipe *p, struct usb_ss_pipe_res *r)
{
	rmw(p, p->bist + BIST_CFG1, 0, 0x1u);
	rmw(p, p->bist + BIST_OV1, 0x1e000000u, 0x04100000u);
	rmw(p, p->bist + BIST_OV2, 0x660u, 0x220u);
	pulse(p, BIST_CFG1, 0x8u);
	if (poll(p, p->bist + BIST_STAT, 0x100u, 0, T_BIST1)) r->bist_to++;
	pulse(p, BIST_CFG2, 0x20u);
	rmw(p, p->bist + BIST_OV1, 0x1e000000u, 0x06000000u);
	rmw(p, p->bist + BIST_OV2, 0x600u, 0x200u);
	pulse(p, BIST_CFG1, 0x8u);
	if (poll(p, p->bist + BIST_STAT, 0x40u, 0x40u, T_BIST2)) r->bist_to++;
	if (poll(p, p->bist + BIST_STAT, 0x100u, 0, T_BIST3)) r->bist_to++;
	pulse(p, BIST_CFG2, 0x20u);
}

static void bist_off(const struct usb_ss_pipe *p)
{
	rmw(p, p->bist + BIST_OV2, 0x660u, 0);
	pulse(p, BIST_CFG1, 0x8u);
	rmw(p, p->bist + BIST_CFG1, 0x1u, 0);
}

/* clock off, 5 us, mode, clock on */
static void set_mux(const struct usb_ss_pipe *p, uint32_t mux)
{
	uint64_t a = p->ph + USB_SS_PH_MUX;

	rmw(p, a, 0x70u, 0);
	dly(p, 5);
	rmw(p, a, 0x3u, mux & 0x3u);
	rmw(p, a, 0x70u, mux & 0x70u);
}

/* entry common to both directions: AON check, RXDETECT override values 0, RXVALID override on, lock request + ack */
static int enter(const struct usb_ss_pipe *p, struct usb_ss_pipe_res *r)
{
	memset(r, 0, sizeof *r);
	if (!p || !p->ops || !p->ph)
		return TB_ERR_INVAL;
	if (!(rd(p, p->ph + USB_SS_PH_AON) & 1u))
		return TB_ERR_INVAL; /* the controller is in reset: the cold form (not done here) applies */
	r->ack_pre = rd(p, p->ph + USB_SS_PH_LOCK_ACK);
	rmw(p, p->ph + USB_SS_PH_OVERRIDE_VAL, 0xeu, 0);
	rmw(p, p->ph + USB_SS_PH_OVERRIDE, 0, 0x1u);
	rmw(p, p->ph + USB_SS_PH_LOCK_REQ, 0, 0x1u);
	r->lock_to = poll(p, p->ph + USB_SS_PH_LOCK_ACK, 0x1u, 0x1u, T_LOCK) != TB_OK;
	r->ack_lock = rd(p, p->ph + USB_SS_PH_LOCK_ACK);
	return TB_OK;
}

/* overrides off, lock release + ack clear */
static void leave(const struct usb_ss_pipe *p, struct usb_ss_pipe_res *r)
{
	rmw(p, p->ph + USB_SS_PH_OVERRIDE, 0x1u, 0);
	rmw(p, p->ph + USB_SS_PH_OVERRIDE, 0x4u, 0);
	rmw(p, p->ph + USB_SS_PH_LOCK_REQ, 0x1u, 0);
	r->unlock_to = poll(p, p->ph + USB_SS_PH_LOCK_ACK, 0x1u, 0, T_LOCK) != TB_OK;
}

int usb_ss_pipe_to_usb3(const struct usb_ss_pipe *p, struct usb_ss_pipe_res *r)
{
	int e = enter(p, r);

	if (e)
		return e;
	if (p->bist)
		bist_on(p, r);
	rmw(p, p->ph + USB_SS_PH_NONSEL, 0x100fu, 0x3u); /* NPD 3, NATIVE_RESET 0 */
	r->ns_to = poll(p, p->ph + USB_SS_PH_NONSEL, 0x100fu, 0x3u, T_NS) != TB_OK;
	r->ns = rd(p, p->ph + USB_SS_PH_NONSEL);
	if (p->bist)
		bist_off(p);
	set_mux(p, USB_SS_PIPE_MUX_USB3);
	leave(p, r);
	r->mux = rd(p, p->ph + USB_SS_PH_MUX);
	r->ready = p->cfg && poll(p, p->cfg + USB_SS_CFG_PIPE_READY, 1u << 30, 1u << 30, T_READY) == TB_OK;
	r->cfg28 = p->cfg ? rd(p, p->cfg + USB_SS_CFG_PIPE_READY) : 0;
	return r->ready ? TB_OK : TB_ERR_TIMEOUT;
}

int usb_ss_pipe_to_dummy(const struct usb_ss_pipe *p, struct usb_ss_pipe_res *r)
{
	int e = enter(p, r);

	if (e)
		return e;
	set_mux(p, USB_SS_PIPE_MUX_DUMMY);
	leave(p, r);
	rmw(p, p->ph + USB_SS_PH_NONSEL, 0x100fu, 0x1002u); /* NPD 2, NATIVE_RESET 1 */
	r->ns = rd(p, p->ph + USB_SS_PH_NONSEL);
	r->mux = rd(p, p->ph + USB_SS_PH_MUX);
	r->cfg28 = p->cfg ? rd(p, p->cfg + USB_SS_CFG_PIPE_READY) : 0;
	return TB_OK;
}
