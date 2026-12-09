/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* rtkit_lite.h: minimal RTKit client for the ACIO M3 (and, attach variant, dcpextN).
 *
 * Message layouts are protocol facts; the public Linux rtkit.c was read only to
 * confirm them and to derive the test vectors (labels below), no code is copied.
 *
 * LABELS
 *  PROVEN   mailbox register offsets and bits (MXWrap inbox / outbox, inbox-full / outbox-empty status);
 *           ADT IRQ index 1 = inbox empty, index 2 = outbox not empty;
 *           the ACIO firmware is an RTKit image with endpoints management / crashlog / syslog / drmb, management
 *           type = bits 55:52, accepts protocol versions 0xb..0xc with min == max in the reply.
 *  INFERRED endpoint numbers (0 mgmt, 1 crashlog, 2 syslog, 3 debug, 4 ioreport, 8 oslog), message type numbers
 *           (HELLO 1, HELLO_ACK 2, STARTEP 5, IOP_PWR 6/7, EPMAP 8, AP_PWR 0xb), field positions of EPMAP / STARTEP /
 *           buffer request / syslog, power state values (0x20 ON, 0x220 INIT, 0x10 QUIESCED, 0x01 SLEEP): all from
 *           public Asahi RTKit (hypothesis for the M5): the macOS side of this layer was not examined.
 *  UNKNOWN  whether the ACIO of this SoC needs IOP_PWR INIT from the AP after the CIO-reconfig handshake or says HELLO by
 *           itself (RTKL_START_INIT selects); whether 32-bit accesses to the 64-bit mailbox data
 *           registers are accepted (we write lo, hi, then msg1 low word; read lo, hi, then msg1, which pops).
 *
 * PERFORMANCE: everything is event driven. rtkl_outbox_irq runs from the outbox-not-empty
 * interrupt (ADT index 2, armed while the M3 runs); rtkl_inbox_irq runs from the inbox-empty interrupt (ADT
 * index 1), which the client arms ONLY while a send is blocked on a full inbox (cfg.inbox_irq) and disarms when
 * the queue is empty. There is no polling in steady state. rtkl_wait_state is a bring-up helper only (tbmon,
 * before interrupts exist): a bounded poll32 on the outbox-empty bit, its event alternative is rtkl_outbox_irq.
 * No globals: all state is in struct rtkl; no allocation.
 */
#ifndef TBCORE_RTKIT_LITE_H
#define TBCORE_RTKIT_LITE_H

#include <stdint.h>
#include "tbcore_ops.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Additional result codes (tbcore_ops.h codes are -1..-3). */
#define RTKL_ERR_BUSY  (-10) /* inbox full and the send queue is full */
#define RTKL_ERR_STATE (-11) /* call refused in the current state (guards) */
#define RTKL_ERR_PROTO (-12) /* protocol violation (version, unexpected message) */

/* Mailbox registers, offsets from acio-cpuN reg (PROVEN). */
#define RTKL_A2I_CTRL  0x110u /* bit 16 = inbox full */
#define RTKL_A2I_SEND0 0x800u /* 64-bit message word, low dword here, high at +4 */
#define RTKL_A2I_SEND1 0x808u /* low byte = endpoint; this write commits the message (INFERRED) */
#define RTKL_I2A_CTRL  0x114u /* bit 17 = outbox empty */
#define RTKL_I2A_RECV0 0x830u
#define RTKL_I2A_RECV1 0x838u /* reading it pops the message (INFERRED from public mailbox.c) */
#define RTKL_CTRL_FULL  0x00010000u
#define RTKL_CTRL_EMPTY 0x00020000u

/* Endpoints (INFERRED, public RTKit). Application endpoints start at 0x20. */
#define RTKL_EP_MGMT 0u
#define RTKL_EP_CRASHLOG 1u
#define RTKL_EP_SYSLOG 2u
#define RTKL_EP_DEBUG 3u
#define RTKL_EP_IOREPORT 4u
#define RTKL_EP_OSLOG 8u
#define RTKL_EP_APP_START 0x20u

/* Management message types, bits 59:52 (type field start 52 is PROVEN for ciof; numbers INFERRED). */
#define RTKL_MGMT_HELLO 1u
#define RTKL_MGMT_HELLO_ACK 2u
#define RTKL_MGMT_STARTEP 5u
#define RTKL_MGMT_IOP_PWR 6u
#define RTKL_MGMT_IOP_PWR_ACK 7u
#define RTKL_MGMT_EPMAP 8u
#define RTKL_MGMT_AP_PWR 0xbu

/* Power states (INFERRED, public RTKit). */
#define RTKL_PWR_SLEEP 0x001u
#define RTKL_PWR_QUIESCED 0x010u
#define RTKL_PWR_ON 0x020u
#define RTKL_PWR_INIT 0x220u

/* Protocol version window we accept: ciof accepts 0xb..0xc (PROVEN, we reply min = max = want. */
#define RTKL_VER_MIN 11u
#define RTKL_VER_MAX 12u

#define RTKL_TXQ 8u        /* queued sends while the inbox is full (small, no allocation) */
#define RTKL_DRAIN_MAX 16u /* messages handled per outbox interrupt; the line is level, the rest re-fires */

enum rtkl_state {
	RTKL_IDLE = 0,    /* nothing started / stopped */
	RTKL_WAIT_HELLO,  /* waiting for the HELLO of the IOP */
	RTKL_WAIT_EPMAP,  /* hello acked, waiting for the last EPMAP */
	RTKL_WAIT_PWR,    /* endpoints started, AP_PWR ON sent, waiting for its ack */
	RTKL_RUNNING,     /* session live: both sides ON */
	RTKL_CRASHED,     /* crashlog message seen */
	RTKL_FAILED       /* protocol error or buffer setup failure */
};

/* Client hooks; every one may be NULL. All run inside rtkl_outbox_irq / rtkl_inbox_irq. */
struct rtkl_cfg {
	const struct tb_ops *ops;
	uint64_t mbox_base;           /* acio-cpuN reg */
	void *cb_ctx;
	/* Shared-buffer request (crashlog / syslog / ioreport / oslog). size in bytes, req_iova 0 = please allocate.
	 * Return TB_OK and *iova_out, or a negative code (the session then FAILS). */
	int (*buf_get)(void *cb_ctx, uint8_t ep, uint32_t size, uint64_t req_iova, uint64_t *iova_out);
	void (*crashed)(void *cb_ctx, uint64_t iova, uint32_t size); /* crash message; buffer as given by buf_get */
	void (*syslog)(void *cb_ctx, uint8_t idx, uint32_t n_entries, uint32_t msg_size); /* one syslog entry is ready */
	void (*ep_rx)(void *cb_ctx, uint8_t ep, uint64_t msg0);       /* endpoints this core does not handle */
	void (*inbox_irq)(void *cb_ctx, int on);                       /* arm / disarm the inbox-empty line (ADT idx 1) */
};

struct rtkl_buf { uint64_t iova; uint32_t size; };

struct rtkl {
	struct rtkl_cfg cfg;
	int state;
	uint8_t version;
	uint32_t iop_pwr, ap_pwr;        /* last acknowledged states */
	uint32_t ep_map[8];              /* 256 endpoint bits advertised by the IOP */
	struct { uint64_t m0; uint8_t ep; } txq[RTKL_TXQ];
	unsigned tx_head, tx_n;
	int inbox_armed;
	int need_iop_ack;                /* wait for IOP_PWR ack before AP_PWR ON (INIT / attach starts) */
	int epmap_done, ap_sent;
	struct rtkl_buf crash_buf, sys_buf, io_buf, os_buf;
	uint32_t syslog_n, syslog_size;
	/* counters (host tests, tbmon) */
	unsigned rx_total, rx_dropped, tx_total, tx_queued, irq_calls;
};

enum { RTKL_START_PLAIN = 0, RTKL_START_INIT = 1 /* send IOP_PWR INIT first (UNKNOWN for ACIO, see header) */ };

int rtkl_init(struct rtkl *r, const struct rtkl_cfg *cfg); /* TB_ERR_INVAL when ops / mbox_base missing */

/* Begin a session on a core that was just started (the ACIO CIO-reconfig + M3 run is done by the caller). */
int rtkl_start(struct rtkl *r, int flags);

/* Attach to a core that is ALREADY running (dcpextN): refuses with RTKL_ERR_STATE when the RUN
 * bit read at run_addr & run_mask is clear, when run_addr or run_mask is 0 (no guard = no attach) or when a session
 * is live; otherwise drains the stale outbox (bounded by RTKL_DRAIN_MAX * 4 pops), sends IOP_PWR 0x220 and waits
 * for HELLO. Never writes the CPU control register. */
int rtkl_attach(struct rtkl *r, uint64_t run_addr, uint32_t run_mask);

/* Interrupt entry points. Return the number of messages handled (outbox) or queued sends flushed (inbox). */
int rtkl_outbox_irq(struct rtkl *r);
int rtkl_inbox_irq(struct rtkl *r);

/* Send on an endpoint. Application / non-management endpoints need RTKL_RUNNING. If the inbox is full the message is
 * queued (up to RTKL_TXQ) and the inbox-empty line is armed; RTKL_ERR_BUSY when the queue is full too. */
int rtkl_send(struct rtkl *r, uint8_t ep, uint64_t msg0);

/* Power-state requests. AP ON on a live session is refused (never a second AP_PWR_STATE). */
int rtkl_set_ap_power(struct rtkl *r, uint32_t state);
int rtkl_set_iop_power(struct rtkl *r, uint32_t state);

/* Forget the session (after the core was stopped): state IDLE, queues cleared, inbox line disarmed. */
void rtkl_reset(struct rtkl *r);

int rtkl_ep_advertised(const struct rtkl *r, uint8_t ep);

/* BRING-UP ONLY: wait until state == want (or a terminal state) by blocking on the outbox-empty bit with poll32 and
 * feeding rtkl_outbox_irq. Event alternative: the outbox interrupt. TB_OK, TB_ERR_TIMEOUT or RTKL_ERR_PROTO. */
int rtkl_wait_state(struct rtkl *r, int want, uint32_t timeout_us);

#ifdef __cplusplus
}
#endif

#endif /* TBCORE_RTKIT_LITE_H */
