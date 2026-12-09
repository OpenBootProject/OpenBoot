/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* hpm_mediator.h: event queue, plug count, interrupt mask / clear for an HPM (sn201202x) port.
 * EL2 service TB_HPM_GET / TB_HPM_ACK. Source of every rule: observed behaviour of the reference system (macOS):
 * the SPMI transport, the registers, the event path and mask bits, the hand-off step 2 (read 0x14, clear via 0x18,
 * then 0x1a, 0x5f) and the raw `hpm: trace` line.
 *
 * Pure C99, no globals, no allocation: all state lives in a caller-owned struct hpm_med, so the same
 * code runs in EL2, in the KMDF driver and in host tests.
 *
 * PERFORMANCE RULE: event driven only. Work happens inside hpm_med_irq, called
 * from the SPMI interrupt of one port. Nothing here polls, sleeps or waits; a port with no cable
 * costs zero wake-ups. The only register traffic is the one set of reads / writes per event.
 *
 * Port numbers are logical ports: 1 = hpm0 = the debug link, 2 = hpm1, 3 = hpm2. Port 1 is refused by every call (EL2 refuses, tests assert).
 */
#ifndef TBCORE_HPM_MEDIATOR_H
#define TBCORE_HPM_MEDIATOR_H

#include <stdint.h>
#include "tbcore_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HPM_MED_PORT_DEBUG 1u /* hpm0: refused */
#define HPM_MED_PORT_FIRST 2u /* hpm1 */
#define HPM_MED_PORT_LAST  3u /* hpm2 */
#define HPM_MED_NPORTS     2u

#define HPM_MED_QDEPTH     8u /* visible queue slots per port; one more overflow slot is kept */
#define HPM_REG_INT_LEN    11u /* regs 0x14 / 0x16 / 0x18 are 11 bytes */

/* Extra result codes (tbcore_ops.h TB_ERR_* are -1..-3). */
enum {
	HPM_MED_ERR_REFUSED = -20, /* port 1 / unknown port / register or 4CC outside the allow-list */
	HPM_MED_ERR_EMPTY = -21,   /* no queued event */
	HPM_MED_ERR_STATE = -22,   /* port not enabled */
	HPM_MED_ERR_BUS = -23,     /* the register transport failed */
	HPM_MED_PENDING = -30      /* NOT an error: the bus started a transfer and has not finished it; the call did nothing visible and is made again (see below) */
};

/* Register transport (SPMI), supplied by the platform: EL2 SPMI driver, host fake.
 * Return TB_OK or a negative code. `reg` / `len` as in. A bus that cannot finish a transfer inside the call (the EL2 tick path, where nothing may wait)
 * returns HPM_MED_PENDING for a transfer that is under way; hpm_med_enable / disable / irq then return HPM_MED_PENDING at once, having changed no state
 * (every state change is made after the last transfer), and the caller calls the same function again with the same arguments once the transfer is
 * done: the bus answers the transfers it has already finished from its record, in the same order (tbsvc_hpm_job.c). A synchronous bus never returns it. */
struct hpm_med_bus {
	void *ctx;
	int (*read_reg)(void *ctx, unsigned port, uint8_t reg, uint8_t *buf, unsigned len);
	int (*write_reg)(void *ctx, unsigned port, uint8_t reg, const uint8_t *buf, unsigned len);
};

/* Raw interrupt-event bits (reg 0x14, little-endian byte order as read). PROVEN cross-source:
 * bit 1 plug, bit 8 status update, bit 10 data-status update.
 * INFERRED: bit 0 = app loaded / re-init, bit 2 = overcurrent (normalised bits of
 * processInterruptEvents mapped onto raw bits in setHPMInterruptMask). */
#define HPM_INT_APP     (1u << 0)
#define HPM_INT_PLUG    (1u << 1)
#define HPM_INT_OC      (1u << 2)
#define HPM_INT_STATUS  (1u << 8)
#define HPM_INT_DATA    (1u << 10)

/* Event flags. */
#define HPM_EV_F_COALESCED (1u << 0) /* several hardware events merged (queue was full) */
#define HPM_EV_F_STATUS_ERR (1u << 1) /* read of 0x1a failed: status fields are stale */
#define HPM_EV_F_DATA_ERR   (1u << 2) /* read of 0x5f failed: data fields are stale */
#define HPM_EV_F_REREAD     (1u << 3) /* HPM_INT_APP seen: consumer must do a full re-read */

struct hpm_med_event {
	uint32_t seq;         /* per port, starts at 1, never reused */
	uint32_t plug_count;  /* plug events (bit 1) counted by us up to and including this event */
	uint32_t flags;
	uint8_t int_raw[HPM_REG_INT_LEN]; /* OR of every reg 0x14 read merged into this event */
	uint32_t status_raw;  /* reg 0x1a bytes 0..3 little-endian */
	uint32_t data_raw;    /* reg 0x5f bytes 0..3 little-endian (byte 4 not decoded by macOS table) */
	uint32_t data_n;      /* hpm_data_status_normalise(data_raw, previous) */
	uint32_t status_n;    /* hpm_status_normalise(status_raw) */
};

struct hpm_med_port {
	int enabled;
	uint8_t saved_mask[HPM_REG_INT_LEN]; /* reg 0x16 as found at enable, restored at disable */
	uint32_t next_seq;
	uint32_t plug_count;
	uint32_t last_data_n;
	uint32_t last_status_raw, last_data_raw;
	unsigned head, count;
	struct hpm_med_event q[HPM_MED_QDEPTH];
	int ovf_valid;             /* overflow slot: events that arrived while q was full */
	struct hpm_med_event ovf;
	uint32_t irq_count, err_count;
};

struct hpm_med {
	const struct hpm_med_bus *bus;
	struct hpm_med_port port[HPM_MED_NPORTS];
};

void hpm_med_init(struct hpm_med *m, const struct hpm_med_bus *bus);

/* 1 if `port` is 2 or 3. Port 1 and anything else is not allowed. */
int hpm_med_port_ok(unsigned port);

/* Apple's interrupt mask (reg 0x16) for Type10 + HALType3: read, edit, write.
 * Idempotent. Keeps the found value for hpm_med_disable. */
int hpm_med_enable(struct hpm_med *m, unsigned port);
/* Exit path: write the found mask back. Queue is kept (consumer may still drain it). */
int hpm_med_disable(struct hpm_med *m, unsigned port);

/* Service one SPMI interrupt of `port`, in the macOS order: read 0x14, write the
 * same bytes to 0x18, then read 0x1a and 0x5f. Clearing before reading state means an event that
 * arrives after the clear re-raises the line and an event that arrived before it is covered by the
 * state read: nothing is lost. If the read of 0x14 or the clear fails, nothing is queued and the
 * bits stay pending in hardware (the line stays asserted, so the next interrupt retries).
 * Returns the number of hardware events queued (0 or 1; 0 when 0x14 was all zero) or a negative code. */
int hpm_med_irq(struct hpm_med *m, unsigned port);

/* TB_HPM_GET: copy the oldest unacknowledged event, leave it queued. HPM_MED_ERR_EMPTY if none. */
int hpm_med_get(struct hpm_med *m, unsigned port, struct hpm_med_event *out);
/* TB_HPM_ACK: release every event with seq <= `seq`. Hardware was already cleared in irq, so ack
 * only frees queue slots; a freed slot promotes the overflow slot. Acking an already released seq
 * is a no-op (TB_OK); a seq not yet issued is TB_ERR_INVAL. */
int hpm_med_ack(struct hpm_med *m, unsigned port, uint32_t seq);
unsigned hpm_med_pending(const struct hpm_med *m, unsigned port); /* queued events incl. overflow slot */
uint32_t hpm_med_plug_count(const struct hpm_med *m, unsigned port);

/* Allow-lists. Register read list: only registers macOS reads on an event; 0x14 / 0x16 /
 * 0x18 belong to the mediator. 4CC list for TB_HPM_CMD: SSPS, SCfg, DRST, each a PROVEN constant of the reference system
 * constant; the mediator never issues one itself (completion signalling is UNKNOWN), the
 * list is the check the EL2 service applies before a write. */
int hpm_med_reg_read_allowed(uint8_t reg);
int hpm_med_cmd_allowed(unsigned port, uint32_t fourcc);
int hpm_med_read(struct hpm_med *m, unsigned port, uint8_t reg, uint8_t *buf, unsigned len);

/* Parse one raw `hpm: trace` console line; fields pwr / int / status / data / mode.
 * int is 11 bytes (22 hex digits), status and data are 5 bytes (10 hex digits), byte order as read.
 * Returns TB_OK, or TB_ERR_INVAL when a field is missing or malformed. */
struct hpm_trace {
	unsigned seq;
	uint8_t pwr;
	uint8_t int_raw[HPM_REG_INT_LEN];
	uint8_t status[5];
	uint8_t data[5];
	char mode[5];
};
int hpm_med_parse_trace(const char *line, struct hpm_trace *out);

#ifdef __cplusplus
}
#endif
#endif /* TBCORE_HPM_MEDIATOR_H */
