/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_irq.h: the Thunderbolt interrupt plan (EVENTS-PORTS plan part A): which AIC lines of which port EL2 forwards to which guest INTID,
 * and the values of the hand-off record OPENBOOT_EXT_THUNDERBOLT (type 23) that the firmware turns into the TBN _CRS. Pure C99: no ADT
 * access, no MMIO, no globals. The same function feeds the record (edk2_handoff.c, at the layout fill) and the EL2 rows
 * (tbsvc_irq_el2.c, at the launch), and EL2 refuses its rows when the two results differ, so the SSDT and EL2 cannot disagree.
 *
 * Guest INTID block of port p (2 or 3): TBIRQ_BASE + TBIRQ_STRIDE * (p - 1), 64 lines; port 1 (512..575) is reserved and never emitted.
 *   +0..+24   the acio `interrupts` in ADT order (+h = RX ring h, +12+h = TX ring h, +24 SRAM parity; tb_nhi_layout.h nhi_aic_index)
 *   +25..+28  the acio-cpu `interrupts` in ADT order
 *   +29       dart-acio
 *   +30       the HPM event line: virtual (no AIC vector), raised by EL2 for a live HPM event (tbsvc_hpm.h)
 *   +31       reserved
 *   +32..+36  the ATCn device's five _CRS lines (usb-drd / atc-phy): placeholders, never raised (no EL2 row), unique per port
 *   +40       the DP event line: virtual, raised by EL2 for a forwarded DCP port call or a link-stage change (OB_DCPX images, W2b)
 *   +37..+39, +41..+63  reserved
 * Port 1 (the debug link) is present in the input and in the record (flags PRESENT only); its lines are the forbidden set: a port 2/3 list
 * that names one of them, or two ports that share a vector, is refused (that port gets no forwarding).
 */
#ifndef TBSVC_IRQ_H
#define TBSVC_IRQ_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TBIRQ_NPORTS 3u
#define TBIRQ_BASE 512u
#define TBIRQ_STRIDE 64u
#define TBIRQ_ACIO_N 25u
#define TBIRQ_CPU_N 4u
#define TBIRQ_DART_N 1u
#define TBIRQ_OFF_CPU 25u
#define TBIRQ_OFF_DART 29u
#define TBIRQ_OFF_HPM 30u
#define TBIRQ_OFF_ATC 32u
#define TBIRQ_OFF_DP 40u
#define TBIRQ_ATC_N 5u
#define TBIRQ_NFWD 30u /* forwarded AIC rows per port (acio + acio-cpu + dart-acio) */
#define TBIRQ_NCRS_DP 32u /* with the DP line (OPENBOOT_ACPI_TB_DP FDs): descriptor index 31 */
#define TBIRQ_NCRS 31u /* TBN _CRS interrupt descriptors per port: the 30 forwarded lines and the HPM line */
#define TBIRQ_MAX_ROWS (TBIRQ_NFWD * (TBIRQ_NPORTS - 1u))

/* Record port flags (OpenBootHandoff.h OPENBOOT_TB_P_*, equal by static assert in edk2_handoff.c) */
#define TBIRQ_F_PRESENT (1u << 0) /* the ADT has the acio node */
#define TBIRQ_F_ENABLED (1u << 1) /* policy: the guest may drive the port (port 1: never) */
#define TBIRQ_F_NHI_FWD (1u << 2) /* EL2 forwards the 30 lines at IntidBase + 0..29 */
#define TBIRQ_F_HPM_EV (1u << 3)  /* EL2 can raise IntidBase + 30 for live HPM events (the ENABLE call may still refuse at run time) */
#define TBIRQ_F_PCIE (1u << 4)    /* EL2 serves TB_RC / TB_DART / page 0 for this port's root */
#define TBIRQ_F_DP_EV (1u << 5)   /* EL2 can raise IntidBase + 40 for forwarded DP port calls (OB_DCPX) */

/* SSDT sentinels (TbAcpi.asl): an Interrupt descriptor carries TBIRQ_SENT(port, index), index 0..30 TBN lines, 32..36 ATC lines; the TBEN and
 * hpm-live integers carry TBIRQ_SENT_EN(port) / TBIRQ_SENT_HPM(port). The firmware (TbAcpiPatch.c) replaces each with the record's value. */
#define TBIRQ_SENT_MAGIC 0x0B7B0000u
#define TBIRQ_SENT(port, index) (TBIRQ_SENT_MAGIC | ((uint32_t)(port) << 8) | (uint32_t)(index))
#define TBIRQ_SENT_EN(port) (0x0B7BE000u | (uint32_t)(port))
#define TBIRQ_SENT_HPM(port) (0x0B7BF000u | (uint32_t)(port))

enum {
	TBIRQ_OK = 0,
	TBIRQ_E_ARG = -1,
	TBIRQ_REFUSED_COUNT = 1,   /* a list does not have the expected 25 / 4 / 1 entries */
	TBIRQ_REFUSED_PORT1 = 2,   /* a vector belongs to port 1's lists */
	TBIRQ_REFUSED_DUP = 3,     /* a vector appears twice (inside the port or in an earlier port) */
	TBIRQ_REFUSED_DISABLED = 4 /* the port is not enabled by policy */
};

struct tbirq_port_in {
	uint8_t present; /* the acio node exists */
	uint8_t enabled; /* policy (port 1 is never enabled, whatever this says) */
	uint8_t hpm;     /* the HPM live-event path exists for this port in this image */
	uint8_t pcie;    /* EL2 serves the root complex of this port */
	uint8_t dp;      /* policy: the DP event line (+40) exists in this image (OB_DCPX, tbirq_dp_policy); tbirq_fill leaves it 0 */
	uint8_t n_acio, n_cpu, n_dart;
	uint32_t acio[TBIRQ_ACIO_N], cpu[TBIRQ_CPU_N], dart[TBIRQ_DART_N];
};

struct tbirq_row {
	uint32_t vector, intid;
	uint8_t port, index; /* index = INTID offset inside the port's block (0..29) */
};

struct tbirq_port_out {
	uint8_t port, flags, refused; /* refused: TBIRQ_REFUSED_* when a present, enabled port got no forwarding, else 0 */
	uint8_t n_acio, n_cpu, n_dart;
	uint32_t intid_base, hpm_intid; /* 0 for a port without forwarding */
	uint32_t dp_intid;              /* intid_base + TBIRQ_OFF_DP with TBIRQ_F_DP_EV, else 0 */
};

struct tbirq_plan {
	struct tbirq_port_out p[TBIRQ_NPORTS]; /* p[i] = port i + 1 */
	struct tbirq_row row[TBIRQ_MAX_ROWS];
	unsigned nrows;
};

static inline uint32_t tbirq_base(unsigned port)
{
	return TBIRQ_BASE + TBIRQ_STRIDE * (uint32_t)(port - 1u);
}

/* The port whose block holds `intid` (2 or 3, port 1's block included as 1), 0 outside every block. */
unsigned tbirq_port_of_intid(uint32_t intid);

/* Build the plan from the three port inputs (in[i] = port i + 1). Always fills every output port; returns TBIRQ_OK or TBIRQ_E_ARG. */
int tbirq_plan_build(const struct tbirq_port_in in[TBIRQ_NPORTS], struct tbirq_plan *out);

/* The ADT side, through one accessor: irqs(ctx, path, out, max) returns the number of `interrupts` cells of the node at `path` (at most max
 * copied), or -1 when the node or the property is missing. Paths: /arm-io/acio<n>, /arm-io/acio-cpu<n>, /arm-io/dart-acio<n> (n = port - 1), and
 * /arm-io/nub-spmi-a<b>/hpm<n> (b = 0..3) for the HPM. Policy: port 1 never enabled, ports 2 and 3 enabled, PCIe service on ports 2 and 3 (TB_RC
 * and TB_DART per root: apciec1 = port 2, apciec2 = port 3, EVENTS-PORTS plan C). */
typedef int (*tbirq_irqs_fn)(void *ctx, const char *path, uint32_t *out, unsigned max);
void tbirq_fill(struct tbirq_port_in in[TBIRQ_NPORTS], tbirq_irqs_fn irqs, void *ctx);

/* The DP event line policy: ports 2 and 3 get it in OB_DCPX images, nothing otherwise. Both callers (the record producer in edk2_handoff.c and
 * EL2's tbsvc_irq_el2_init) call it right after tbirq_fill, so the record and EL2's plan cannot differ (tbirq_plan_equal refuses otherwise).
 * The plan still grants the flag only to a port with NHI_FWD, never to port 1. */
static inline void tbirq_dp_policy(struct tbirq_port_in in[TBIRQ_NPORTS])
{
#ifdef OB_DCPX
	in[1].dp = 1;
	in[2].dp = 1;
#else
	(void)in;
#endif
}

/* 1 when the record-visible parts of two plans are equal (flags, counts, INTID bases, rows). */
int tbirq_plan_equal(const struct tbirq_plan *a, const struct tbirq_plan *b);

/* The HPM event line of an SPMI controller (EL2 side, R1-6/R1-7 of the typec design): the slave's event cell n (its first `interrupts`
 * entry) is bit n & 31 of bank n >> 5; enable word at +0x400 + 4 * bank, status word at +0x600 + 4 * bank of the controller's reg[0]. */
#define TBIRQ_SPMI_ENABLE 0x400u
#define TBIRQ_SPMI_STATUS 0x600u
#define TBIRQ_SPMI_BANKS 9u /* banks the controller words cover (cells < 288) */
struct tbirq_spmi_bit {
	uint32_t enable_off, status_off, mask;
	uint8_t bank;
};
/* 0, or -1 for a cell outside the banks */
int tbirq_spmi_bit(uint32_t cell, struct tbirq_spmi_bit *out);
/* The enable bits of the whole controller (en[TBIRQ_SPMI_BANKS]) other than the one bit `own`: 0 none, else the first bank index + 1. */
int tbirq_spmi_foreign(const uint32_t en[TBIRQ_SPMI_BANKS], const struct tbirq_spmi_bit *own);

/* An event-rate window (the EL2 storm guards of the forwarded TB rows and of the HPM controller line): events counted per window of `win` ticks of
 * a monotonic clock; a new window starts with the first event after the old one ended (or after a reset). No timer: an idle line costs nothing. */
struct tbirq_rate {
	uint64_t t0; /* start of the current window */
	uint32_t n;  /* events in it (0 = no window open) */
};
/* One event at `now`: 1 when the current window now holds more than `max` events, else 0. */
int tbirq_rate_note(struct tbirq_rate *r, uint64_t now, uint64_t win, uint32_t max);
/* The next event opens a new window. */
void tbirq_rate_reset(struct tbirq_rate *r);

#ifdef __cplusplus
}
#endif
#endif /* TBSVC_IRQ_H */
