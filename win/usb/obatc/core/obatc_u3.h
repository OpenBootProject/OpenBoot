/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* obatc_u3: the host side of the USB3 tunnel, the PIPE mux of usb-drd<port-1> (pipehandler, usb-drd row 3) from the dummy PHY to the
 * USB4 tunnel. Pure logic over a register accessor, host-tested by tests/tb_host/test_obatc_u3.c. It is the tunnel branch of
 * `tb u3mux <port>` (openboot/src/soc/t6050/tbmon_w.c cmd_u3mux; HW PASS tb5-ud-3: mux 0x22 -> 0x21, ready=1, PORTSC2 CCS=1 speed 5,
 * host USB3 adapter CS_4 0x1080): RXDETECT override values 0 (+0x04 &= ~0xe), RXVALID override on (+0x00 |= 1), lock request and ack
 * (only with AON bit 0, ceiling 6 ms), mux +0x0c: clock field off, 5 us, mode field, clock field, overrides off (+0x00 &= ~1, &= ~4),
 * lock release, then cfg+0x28 bit 30 (PIPE_PHY_READY, ceiling 100 ms). NON_SELECTED_OVERRIDE (+0x20) is never written, PORTSC is
 * never written (no warm reset): usbxhci owns the SS port recovery. The order against the tunnel is the proven one: the CM opens the
 * paths and enables the adapters first, then this mux.
 * Mux back (mux_off): the same sequence with the value read before the switch (the dummy; INFERRED, not run on hardware as a separate
 * step) and no ready wait. Every wait is bounded; nothing here sleeps for its own sake.
 * Row numbers are the logical rows below; the glue maps them to the usb-drd rows 0, 1 and 3 of the node. */
#ifndef OBATC_U3_H
#define OBATC_U3_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { OBATC_U3_ROW_XHCI = 0, OBATC_U3_ROW_CFG = 1, OBATC_U3_ROW_PIPE = 2, OBATC_U3_NROWS = 3 };

#define OBATC_U3_PH_OVR 0x00u
#define OBATC_U3_PH_VAL 0x04u
#define OBATC_U3_PH_MUX 0x0cu
#define OBATC_U3_PH_LOCK 0x10u
#define OBATC_U3_PH_ACK 0x14u
#define OBATC_U3_PH_AON 0x1cu
#define OBATC_U3_PH_NS 0x20u
#define OBATC_U3_CFG_STATUS 0x28u
#define OBATC_U3_READY (1u << 30)
#define OBATC_U3_MUX_TUNNEL 0x21u
#define OBATC_U3_LOCK_US 6000u
#define OBATC_U3_READY_US 100000u
#define OBATC_U3_CCS_US 2000000u
#define OBATC_U3_PORTSC_OFF 0x410u /* from the operational base: SS root port 2 */

struct obatc_u3_io {
	void *ctx;
	uint32_t (*rd)(void *ctx, unsigned row, uint32_t off);
	void (*wr)(void *ctx, unsigned row, uint32_t off, uint32_t v);
	uint64_t (*now_us)(void *ctx);
	void (*pause_us)(void *ctx, uint32_t us); /* the poll interval of a bounded wait, and the 5 us of the sequence */
};

struct obatc_u3_res {
	uint32_t mux_before, mux_after, aon, ack, ns, cfg28;
	unsigned locked;  /* lock handshake ran (AON bit 0) */
	unsigned ready;   /* PIPE_PHY_READY seen */
};

/* Switch the mux to `mux` (OBATC_U3_MUX_TUNNEL for the tunnel). 0 = done and ready (or, with wait_ready 0, done); -1 = no ready within
 * the ceiling (everything was written); -2 = the lock ack did not come (the sequence continued as the monitor's does; reported). */
int obatc_u3_mux(const struct obatc_u3_io *io, unsigned mux, unsigned wait_ready, struct obatc_u3_res *res);

/* PORTSC of the SS root port (read only), polled until CCS (bit 0) with the ceiling in us; *portsc is the last value. 1 = CCS. */
int obatc_u3_wait_ccs(const struct obatc_u3_io *io, uint32_t us, uint32_t *portsc);

#ifdef __cplusplus
}
#endif

#endif
